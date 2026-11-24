/* Copyright (C) 2025 FIAS, Goethe-Universität Frankfurt am Main
   SPDX-License-Identifier: GPL-3.0-only
   Author: Jan de Cuveland */

#include "TsBuilder.hpp"
#include "SubTimeslice.hpp"
#include "System.hpp"
#include "TsbProtocol.hpp"
#include "Utility.hpp"
#include "log_short.hpp"
#include <arpa/inet.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <netdb.h>
#include <netinet/in.h>
#include <optional>
#include <sched.h>
#include <span>
#include <string>
#include <sys/socket.h>
#include <sys/types.h>
#include <ucp/api/ucp.h>
#include <ucp/api/ucp_compat.h>
#include <ucs/type/status.h>

using fles::tsb::parse_collection;
using fles::tsb::to_bytes;
using fles::tsb::TsFlag;

TsBuilder::TsBuilder(volatile sig_atomic_t* signal_status,
                     fles::TimesliceShmBuffer& timeslice_buffer,
                     std::string_view manager_address,
                     int64_t timeout_ns,
                     cbm::Monitor* monitor)
    : m_signal_status(signal_status), m_timeslice_buffer(timeslice_buffer),
      m_manager_address(manager_address), m_timeout_ns(timeout_ns),
      m_hostname(fles::system::current_hostname()),
      m_builder_info(m_hostname, fles::system::current_pid()),
      m_monitor(monitor) {
  // Initialize event handling
  m_epoll_fd = epoll_create1(EPOLL_CLOEXEC);
  if (m_epoll_fd == -1) {
    throw std::runtime_error("epoll_create1 failed");
  }
}

TsBuilder::~TsBuilder() {
  if (m_epoll_fd != -1) {
    close(m_epoll_fd);
  }
}

// Main operation loop

void TsBuilder::run() {
  if (!ucx::util::init(m_context, m_worker, m_epoll_fd, m_ucx_loop_mode)) {
    ERROR("Failed to initialize UCX");
    return;
  }
  if (auto memh = ucx::util::register_memory(
          m_context, m_timeslice_buffer.get_memory_region())) {
    m_buffer_memh = *memh;
  }
  if (!ucx::util::set_receive_handler(m_worker, AM_MANAGER_ASSIGN_TS,
                                      on_manager_assign_ts, this)) {
    ERROR("Failed to register receive handlers");
    return;
  }
  connect_to_manager_if_needed();
  send_periodic_status_to_manager();
  report_status();

  while (*m_signal_status == 0) {
    if (ucp_worker_progress(m_worker) != 0) {
      continue;
    }
    if (auto completion = m_timeslice_buffer.try_receive_completion()) {
      process_completion(completion->id);
      continue;
    }
    m_tasks.timer();

    if (!ucx::util::arm_worker_and_wait(m_worker, m_epoll_fd, 100,
                                        m_ucx_loop_mode)) {
      break;
    }
  }

  disconnect_from_manager();
  disconnect_from_senders();
  // Drain remaining UCX internal operations (e.g., rendezvous protocol
  // buffers) before destroying the worker
  while (ucp_worker_progress(m_worker) != 0) {
  }
  if (m_buffer_memh != nullptr) {
    ucx::util::unregister_memory(m_context, m_buffer_memh);
    m_buffer_memh = nullptr;
  }
  ucx::util::cleanup(m_context, m_worker);
}

// Manager connection management

void TsBuilder::connect_to_manager_if_needed() {
  std::chrono::system_clock::time_point now = std::chrono::system_clock::now();
  if (!m_manager_connecting && !m_manager_connected && *m_signal_status == 0) {
    connect_to_manager();
  }

  m_tasks.add([this] { connect_to_manager_if_needed(); },
              now + m_manager_retry_interval);
}

void TsBuilder::connect_to_manager() {
  assert(!m_manager_connecting && !m_manager_connected);

  auto [address, port] =
      ucx::util::parse_address(m_manager_address, DEFAULT_MANAGER_PORT);
  auto ep_result =
      ucx::util::connect(m_worker, address, port, on_manager_error, this);
  if (ep_result) {
    if (!m_mute_manager_reconnect) {
      INFO("Trying to connect to manager at '{}:{}'", address, port);
    }
  } else {
    if (!m_mute_manager_reconnect) {
      ERROR("Failed to connect to manager at '{}:{}': {}", address, port,
            ep_result.error());
      INFO("Will retry connection to manager every {}s",
           std::chrono::duration_cast<std::chrono::seconds>(
               m_manager_retry_interval)
               .count());
      m_mute_manager_reconnect = true;
    }
    return;
  }

  m_manager_ep = *ep_result;

  // Report the free memory with the registration, so that the manager can
  // assign timeslices right away instead of waiting for the first status
  m_builder_info.bytes_free = m_timeslice_buffer.get_free_memory();
  m_builder_info_bytes = to_bytes(m_builder_info);
  auto header = std::as_bytes(std::span(m_builder_info_bytes));
  bool send_am_ok = ucx::util::send_active_message(
      m_manager_ep, AM_BUILDER_REGISTER, header, {},
      on_manager_register_complete, this, UCP_AM_SEND_FLAG_REPLY);
  if (!send_am_ok) {
    if (!m_mute_manager_reconnect) {
      WARN("Failed to register with manager at '{}:{}'", address, port);
      INFO("Will retry connection to manager every {}s",
           std::chrono::duration_cast<std::chrono::seconds>(
               m_manager_retry_interval)
               .count());
      m_mute_manager_reconnect = true;
    }
    ucx::util::close_endpoint(m_worker, m_manager_ep, true);
    m_manager_ep = nullptr;
    return;
  }

  m_manager_connecting = true;
}

void TsBuilder::handle_manager_error(ucp_ep_h ep, ucs_status_t status) {
  if (ep != m_manager_ep) {
    ERROR("Received error for unknown endpoint: {}", status);
    return;
  }

  if (m_manager_connected) {
    WARN("Disconnected from manager: {}", status);
  }
  m_manager_connected = false;
  disconnect_from_manager(true);
}

void TsBuilder::handle_manager_register_complete(ucs_status_ptr_t request,
                                                 ucs_status_t status) {
  m_manager_connecting = false;

  if (status != UCS_OK) {
    if (!m_mute_manager_reconnect) {
      WARN("Failed to register with manager: {}", status);
      INFO("Will retry connection to manager every {}s",
           std::chrono::duration_cast<std::chrono::seconds>(
               m_manager_retry_interval)
               .count());
      m_mute_manager_reconnect = true;
    }
  } else {
    m_manager_connected = true;
    m_mute_manager_reconnect = false;
    INFO("Registered with manager");
  }

  if (request != nullptr) {
    ucp_request_free(request);
  }
};

void TsBuilder::disconnect_from_manager(bool force) {
  if (m_manager_connected) {
    INFO("Disconnecting from manager");
  }
  m_manager_connecting = false;
  m_manager_connected = false;

  if (m_manager_ep == nullptr) {
    return;
  }

  ucx::util::close_endpoint(m_worker, m_manager_ep, force);
  m_manager_ep = nullptr;
}

// Manager message handling

void TsBuilder::send_status_to_manager(uint64_t event, TsId id) {
  if (!m_manager_connected) {
    WARN("Cannot send status to disconnected manager");
    return;
  }

  uint64_t bytes_free = m_timeslice_buffer.get_free_memory();
  std::array<uint64_t, 3> hdr{event, id, bytes_free};
  auto header = std::as_bytes(std::span(hdr));

  ucx::util::send_active_message(m_manager_ep, AM_BUILDER_STATUS, header, {},
                                 ucx::util::on_generic_send_complete, this,
                                 UCP_AM_SEND_FLAG_COPY_HEADER |
                                     UCP_AM_SEND_FLAG_REPLY);
}

void TsBuilder::send_periodic_status_to_manager() {
  constexpr auto interval = std::chrono::seconds(1);
  std::chrono::system_clock::time_point now = std::chrono::system_clock::now();

  if (m_manager_connected) {
    send_status_to_manager(BUILDER_EVENT_NO_OP, 0);
  }

  m_tasks.add([this] { send_periodic_status_to_manager(); }, now + interval);
}

void TsBuilder::check_for_timeout(TsId id) {
  if (m_ts_handles.contains(id)) {
    auto& tsh = *m_ts_handles.at(id);
    if (tsh.is_published) {
      return;
    }
    TS_WARN(id, "Build timeout (after {} ms)",
            logging::field("build_time_ms", (fles::system::current_time_ns() -
                                             tsh.allocated_at_ns + 500000) /
                                                1000000));
    for (std::size_t i = 0; i < tsh.states.size(); ++i) {
      if (tsh.states[i] == StState::Requested ||
          tsh.states[i] == StState::Receiving) {
        // Cancel potential ongoing receive operations. The sender has been
        // asked for the data and will send the remaining blocks, so drain
        // them.
        TS_DEBUG(id, "s{}/{}| Canceling receive operations", i,
                 tsh.sender_ids.size());
        cancel_data_recvs(id, i, true);
      }
    }
  }
}

ucs_status_t TsBuilder::handle_manager_assign_ts(
    const void* header,
    size_t header_length,
    void* data,
    size_t length,
    [[maybe_unused]] const ucp_am_recv_param_t* param) {
  auto hdr = std::span<const uint64_t>(static_cast<const uint64_t*>(header),
                                       header_length / sizeof(uint64_t));
  if (hdr.size() != 2 || length == 0) {
    ERROR("Received invalid subtimeslice collection from manager");
    return UCS_OK;
  }

  const TsId id = hdr[0];
  const uint64_t ms_data_size = hdr[1];

  if (m_ts_handles.contains(id)) {
    TS_ERROR(id, "Received duplicate subtimeslice collection");
    return UCS_OK;
  }

  auto desc =
      parse_collection(std::span(static_cast<const std::byte*>(data), length));
  if (!desc) {
    TS_ERROR(id, "Failed to deserialize subtimeslice collection");
    return UCS_OK;
  }

  // Try to allocate memory for the content
  auto* buffer = m_timeslice_buffer.allocate(ms_data_size);
  if (buffer == nullptr) {
    TS_INFO(id, "Failed to allocate {} of contiguous memory (free: {} of {})",
            human_readable_count(ms_data_size, true),
            human_readable_count(m_timeslice_buffer.get_free_memory(), true),
            human_readable_count(m_timeslice_buffer.get_size(), true));
    send_status_to_manager(BUILDER_EVENT_OUT_OF_MEMORY, id);
    return UCS_OK;
  }

  m_ts_handles.emplace(id,
                       std::make_unique<TsHandle>(buffer, std::move(*desc)));
  auto& tsh = *m_ts_handles.at(id);
  m_timeslice_count++;
  send_status_to_manager(BUILDER_EVENT_ALLOCATED, id);

  TS_DEBUG(id, "Received assignment ({}s, {})", tsh.sender_ids.size(),
           human_readable_count(ms_data_size, true));

  // Pre-post the tag-matched receives into the registered timeslice buffer
  // BEFORE asking senders for the contributions, so the recvs are "expected"
  // by the time the senders start sending (no rendezvous CTS round-trip).
  for (std::size_t i = 0; i < tsh.sender_ids.size(); ++i) {
    post_tag_recvs(tsh, i);
  }

  // Ask senders for the contributions
  for (std::size_t i = 0; i < tsh.sender_ids.size(); ++i) {
    if (tsh.states[i] != StState::Allocated) {
      // Posting the receives failed; do not trigger unmatched sends
      continue;
    }
    send_request_to_sender(tsh.sender_ids[i], id, i);
    update_st_state(tsh, i, StState::Requested);
  }

  // Handle potential future timeout
  m_tasks.add([this, id] { check_for_timeout(id); },
              std::chrono::system_clock::now() +
                  std::chrono::nanoseconds(m_timeout_ns));

  return UCS_OK;
}

// Sender connection management

void TsBuilder::connect_to_sender(const std::string& sender_id) {
  auto [address, port] =
      ucx::util::parse_address(sender_id, DEFAULT_SENDER_PORT);
  auto ep = ucx::util::connect(m_worker, address, port, on_sender_error, this);
  if (ep) {
    DEBUG("Connecting to sender at '{}:{}'", address, port);
  } else {
    ERROR("Failed to connect to sender at '{}:{}'", address, port);
    return;
  }

  m_sender_to_ep[sender_id] = *ep;
  m_ep_to_sender[*ep] = sender_id;
}

void TsBuilder::handle_sender_error(ucp_ep_h ep, ucs_status_t status) {
  if (!m_ep_to_sender.contains(ep)) {
    ERROR("Received error for unknown sender endpoint: {}", status);
    return;
  }
  ucx::util::close_endpoint(m_worker, ep, true);

  auto sender = m_ep_to_sender[ep];
  INFO("Sender '{}' disconnected: {}", sender, status);

  m_ep_to_sender.erase(ep);
  m_sender_to_ep.erase(sender);
}

void TsBuilder::disconnect_from_senders() {
  // Cancel all in-flight receive operations first. Cancellation may complete
  // a request synchronously, and the completion callback erases it from the
  // map, so do not iterate the map while canceling.
  // No sinks are posted for these, and the existing sinks are canceled too.
  std::vector<ucs_status_ptr_t> to_cancel;
  to_cancel.reserve(m_active_data_recv_requests.size());
  for (auto& [request, info] : m_active_data_recv_requests) {
    info.drain_if_canceled = false;
    to_cancel.push_back(request);
  }
  for (auto* request : to_cancel) {
    if (m_active_data_recv_requests.contains(request)) {
      ucp_request_cancel(m_worker, request);
    }
  }
  to_cancel.clear();
  for (const auto& [request, serial] : m_sink_requests) {
    to_cancel.push_back(request);
  }
  for (auto* request : to_cancel) {
    if (m_sink_requests.contains(request)) {
      ucp_request_cancel(m_worker, request);
    }
  }
  // Progress worker to process cancellations
  while (ucp_worker_progress(m_worker) != 0) {
  }

  if (m_ep_to_sender.empty()) {
    return;
  }
  INFO("Disconnecting from {} senders", m_ep_to_sender.size());

  // Collect endpoints and clear maps before closing, so that error
  // callbacks during close do not modify the maps during iteration
  std::vector<ucp_ep_h> eps_to_close;
  eps_to_close.reserve(m_ep_to_sender.size());
  for (const auto& [ep, _] : m_ep_to_sender) {
    eps_to_close.push_back(ep);
  }
  m_ep_to_sender.clear();
  m_sender_to_ep.clear();

  for (auto* ep : eps_to_close) {
    ucx::util::close_endpoint(m_worker, ep, true);
  }
}

// Sender message handling

void TsBuilder::post_tag_recvs(TsHandle& tsh, std::size_t ci) {
  const ucp_tag_t tag = make_st_data_tag(tsh.id, static_cast<uint32_t>(ci));
  const ucp_tag_t tag_mask = ~ucp_tag_t{0}; // exact match

  // Post one receive per transfer block, all with the same tag: tag matching
  // is FIFO per tag, and the sender sends the blocks in the same order.
  for (const auto& block : tsh.blocks[ci]) {
    ucp_request_param_t req_param{};
    req_param.op_attr_mask =
        UCP_OP_ATTR_FIELD_CALLBACK | UCP_OP_ATTR_FIELD_USER_DATA;
    req_param.cb.recv = on_sender_data_recv_complete;
    req_param.user_data = this;
    if (m_buffer_memh != nullptr && block.size > 0) {
      // The timeslice buffer is registered as a whole; hand that
      // registration to UCX so it does not register each receive range
      req_param.op_attr_mask |= UCP_OP_ATTR_FIELD_MEMH;
      req_param.memh = m_buffer_memh;
    }

    ucs_status_ptr_t request =
        ucp_tag_recv_nbx(m_worker, tsh.buffer + block.offset, block.size, tag,
                         tag_mask, &req_param);

    if (UCS_PTR_IS_ERR(request)) {
      ucs_status_t status = UCS_PTR_STATUS(request);
      TS_ERROR(tsh.id, "s{}/{}| Failed to post tag recv: {}", ci,
               tsh.sender_ids.size(), status);
      update_st_state(tsh, ci, StState::Failed);
      cancel_data_recvs(tsh.id, ci);
      return;
    }

    if (request == nullptr) {
      // Already completed (shouldn't normally happen for a pre-posted recv
      // since the matching send hasn't been requested yet, but handle it).
      complete_block(tsh, ci);
      continue;
    }

    m_active_data_recv_requests[request] = {tsh.id, ci, block.size};
  }
}

// Cancel all outstanding data receive operations of one contribution.
// Collect the requests first: ucp_request_cancel may invoke the completion
// callback inline, which erases from m_active_data_recv_requests.
// That callback can also re-enter this function and cancel (and free) the
// remaining requests of the contribution, so re-check every request against
// the map before cancelling it.
//
// With `drain`, each receive that is actually canceled (i.e., not already
// matched) is replaced by a sink receive, see m_sink_requests.
void TsBuilder::cancel_data_recvs(TsId id, std::size_t ci, bool drain) {
  std::vector<ucs_status_ptr_t> to_cancel;
  for (auto& [request, info] : m_active_data_recv_requests) {
    if (info.id == id && info.ci == ci) {
      info.drain_if_canceled = info.drain_if_canceled || drain;
      to_cancel.push_back(request);
    }
  }
  for (auto* request : to_cancel) {
    if (m_active_data_recv_requests.contains(request)) {
      ucp_request_cancel(m_worker, request);
    }
  }
}

void TsBuilder::post_sink_recv(TsId id, std::size_t ci) {
  const ucp_tag_t tag = make_st_data_tag(id, static_cast<uint32_t>(ci));
  const ucp_tag_t tag_mask = ~ucp_tag_t{0}; // exact match
  static std::byte sink{};

  ucp_request_param_t req_param{};
  req_param.op_attr_mask =
      UCP_OP_ATTR_FIELD_CALLBACK | UCP_OP_ATTR_FIELD_USER_DATA;
  req_param.cb.recv = on_sink_recv_complete;
  req_param.user_data = this;

  ucs_status_ptr_t request =
      ucp_tag_recv_nbx(m_worker, &sink, 0, tag, tag_mask, &req_param);
  if (UCS_PTR_IS_ERR(request)) {
    TS_ERROR(id, "s{}| Failed to post sink recv: {}", ci,
             UCS_PTR_STATUS(request));
    return;
  }
  if (request == nullptr) {
    m_late_block_count++;
    return;
  }

  const uint64_t serial = ++m_sink_serial;
  m_sink_requests[request] = serial;
  m_tasks.add(
      [this, request, serial] {
        auto it = m_sink_requests.find(request);
        if (it != m_sink_requests.end() && it->second == serial) {
          ucp_request_cancel(m_worker, request);
        }
      },
      std::chrono::system_clock::now() + m_sink_lifetime);
}

void TsBuilder::handle_sink_recv_complete(void* request, ucs_status_t status) {
  m_sink_requests.erase(request);
  if (status == UCS_OK || status == UCS_ERR_MESSAGE_TRUNCATED) {
    // A late block (truncated to size 0) or a zero-size message
    m_late_block_count++;
  } else if (status != UCS_ERR_CANCELED) {
    ERROR("Sink recv operation completed with status: {}", status);
  }
  ucp_request_free(request);
}

// Account for a completed transfer block; the contribution is complete when
// all of its blocks have been received.
void TsBuilder::complete_block(TsHandle& tsh, std::size_t ci) {
  assert(tsh.blocks_remaining[ci] > 0);
  if (--tsh.blocks_remaining[ci] == 0) {
    m_component_count++;
    update_st_state(tsh, ci, StState::Complete);
  }
}

void TsBuilder::send_request_to_sender(const std::string& sender_id,
                                       TsId id,
                                       std::size_t ci) {
  if (!m_sender_to_ep.contains(sender_id)) {
    DEBUG("Connecting to sender '{}'", sender_id);
    connect_to_sender(sender_id);
    if (!m_sender_to_ep.contains(sender_id)) {
      return;
    }
  }

  auto* ep = m_sender_to_ep[sender_id];
  const uint64_t tag = make_st_data_tag(id, static_cast<uint32_t>(ci));
  std::array<uint64_t, 2> hdr{id, tag};
  auto header = std::as_bytes(std::span(hdr));

  // PROBLEM HERE: In the first invocation after connecting, we run into a UCX
  // bug. UCX versions between 1.16 and 1.18 do not handle
  // UCP_AM_SEND_FLAG_COPY_HEADER correctly when using protocol version 2,
  // leading to data corruption. As a workaround, start the program with
  // UCX_PROTO_ENABLE=n to disable protocol version 2 if you are not using
  // UCX 1.19 or later. See: https://github.com/openucx/ucx/issues/10424

  ucx::util::send_active_message(ep, AM_BUILDER_REQUEST_ST, header, {},
                                 ucx::util::on_generic_send_complete, this,
                                 UCP_AM_SEND_FLAG_COPY_HEADER |
                                     UCP_AM_SEND_FLAG_REPLY);
}

void TsBuilder::handle_sender_data_recv_complete(
    void* request, ucs_status_t status, [[maybe_unused]] size_t length) {
  if (UCS_PTR_IS_ERR(request)) {
    ERROR("Data recv operation failed: {}", status);
  } else if (status != UCS_OK && status != UCS_ERR_CANCELED) {
    // canceled receives are expected after a build timeout
    ERROR("Data recv operation completed with status: {}", status);
  }

  if (!m_active_data_recv_requests.contains(request)) {
    ERROR("Received completion for unknown data recv request");
  } else {
    auto [id, ci, expected_size, drain] =
        m_active_data_recv_requests.at(request);
    m_active_data_recv_requests.erase(request);

    if (status == UCS_ERR_CANCELED && drain) {
      // The sender will still send this block
      post_sink_recv(id, ci);
    }

    if (!m_ts_handles.contains(id)) {
      TS_ERROR(id, "Received completion for unknown timeslice");
      if (request != nullptr) {
        ucp_request_free(request);
      }
      return;
    }
    auto& tsh = *m_ts_handles.at(id);
    if (ci >= tsh.ms_data_sizes.size()) {
      TS_ERROR(id, "Received completion for unknown contribution index {}", ci);
      if (request != nullptr) {
        ucp_request_free(request);
      }
      return;
    }
    if (status != UCS_OK || length != expected_size) {
      if (status == UCS_OK) {
        TS_ERROR(id,
                 "s{}/{}| Unexpected received block length: expected {}, "
                 "got {}",
                 ci, tsh.sender_ids.size(), expected_size, length);
      }
      update_st_state(tsh, ci, StState::Failed);
      // Cancel the remaining pre-posted receives of this contribution. After
      // the zero-size "not found" reply from the sender no more blocks
      // follow; otherwise the sender still sends them, so drain them.
      cancel_data_recvs(id, ci, status != UCS_ERR_CANCELED && length > 0);
    } else {
      m_byte_count += length;
      complete_block(tsh, ci);
    }
  }

  if (request != nullptr) {
    ucp_request_free(request);
  }
}

// Queue processing

void TsBuilder::process_completion(TsId id) {
  if (!m_ts_handles.contains(id)) {
    TS_ERROR(id, "Received completion for unknown timeslice");
    return;
  }
  const uint64_t published_at_ns = m_ts_handles.at(id)->published_at_ns;
  const uint64_t now_ns = fles::system::current_time_ns();
  m_timeslice_buffer.deallocate(m_ts_handles.at(id)->buffer);
  m_ts_handles.erase(id);
  send_status_to_manager(BUILDER_EVENT_RELEASED, id);
  TS_DEBUG(id, "Released (after {} ms)",
           (now_ns - published_at_ns + 500000) / 1000000);
}

// Helper methods

void TsBuilder::update_st_state(TsHandle& tsh,
                                std::size_t contribution_index,
                                StState new_state) {
  assert(contribution_index < tsh.states.size());
  if (new_state == tsh.states[contribution_index]) {
    return;
  }
  const uint64_t now_ns = fles::system::current_time_ns();
  if (now_ns - tsh.state_change_at_ns[contribution_index] < 1000000) {
    TS_DEBUG(tsh.id, "s{}/{}| State: {} -> {}", contribution_index,
             tsh.sender_ids.size(), to_string(tsh.states[contribution_index]),
             to_string(new_state));
  } else {
    TS_DEBUG(tsh.id, "s{}/{}| State: {} -> {} (after {} ms)",
             contribution_index, tsh.sender_ids.size(),
             to_string(tsh.states[contribution_index]), to_string(new_state),
             (now_ns - tsh.state_change_at_ns[contribution_index] + 500000) /
                 1000000);
  }
  tsh.states[contribution_index] = new_state;
  tsh.state_change_at_ns[contribution_index] = now_ns;
  if (new_state == StState::Complete || new_state == StState::Failed) {
    if (std::all_of(tsh.states.begin(), tsh.states.end(), [](StState state) {
          return state == StState::Complete || state == StState::Failed;
        })) {
      // All contributions are complete (or failed), publish the timeslice
      if (!tsh.is_published) {
        send_status_to_manager(BUILDER_EVENT_RECEIVED, tsh.id);
        StDescriptor ts_desc = build_published_descriptor(tsh);
        m_timeslice_buffer.send_work_item(tsh.id, ts_desc);
        tsh.is_published = true;
        tsh.published_at_ns = fles::system::current_time_ns();
        m_publish_stats.add(tsh.published_at_ns - tsh.allocated_at_ns,
                            static_cast<int64_t>(tsh.published_at_ns) -
                                static_cast<int64_t>(ts_desc.start_time_ns +
                                                     ts_desc.duration_ns));
        if (ts_desc.has_flag(TsFlag::MissingSubtimeslices)) {
          TS_INFO(tsh.id, "Published incomplete timeslice (after {} ms)",
                  logging::field(
                      "build_time_ms",
                      (tsh.published_at_ns - tsh.allocated_at_ns + 500000) /
                          1000000));
          m_timeslice_incomplete_count++;
        } else {
          TS_DEBUG(tsh.id, "Published (after {} ms)",
                   logging::field(
                       "build_time_ms",
                       (tsh.published_at_ns - tsh.allocated_at_ns + 500000) /
                           1000000));
        }
      }
    }
  }
}

StDescriptor TsBuilder::build_published_descriptor(TsHandle& tsh) const {
  // The manager has already merged per-sender descriptors into
  // tsh.merged_descriptor with offsets relative to the timeslice buffer. Here
  // we only have to make them relative to the shared memory segment and mark
  // the timeslice as incomplete if any contribution did not arrive.
  StDescriptor d = tsh.merged_descriptor;
  for (auto& component : d.components) {
    component.ms_data_offset += m_timeslice_buffer.offset_of(tsh.buffer);
  }
  if (std::any_of(tsh.states.begin(), tsh.states.end(),
                  [](StState s) { return s != StState::Complete; })) {
    d.set_flag(TsFlag::MissingSubtimeslices);
  }
  return d;
}

void TsBuilder::report_status() {
  constexpr auto interval = std::chrono::seconds(1);
  std::chrono::system_clock::time_point now = std::chrono::system_clock::now();

  if (m_monitor != nullptr) {
    size_t timeslices_allocated = m_ts_handles.size();
    // The segment has some extra space for management overhead, so the free
    // memory can exceed the nominal size
    size_t bytes_free = m_timeslice_buffer.get_free_memory();
    size_t bytes_allocated = m_timeslice_buffer.get_size() > bytes_free
                                 ? m_timeslice_buffer.get_size() - bytes_free
                                 : 0;
    cbm::MetricFieldSet fields{
        {"timeslice_count", m_timeslice_count},
        {"component_count", m_component_count},
        {"byte_count", m_byte_count},
        {"timeslice_incomplete_count", m_timeslice_incomplete_count},
        {"late_block_count", m_late_block_count},
        {"timeslices_allocated", timeslices_allocated},
        {"bytes_allocated", bytes_allocated}};
    const auto& ps = m_publish_stats;
    if (ps.count > 0) {
      auto count = static_cast<int64_t>(ps.count);
      fields.emplace_back("published_count", ps.count);
      fields.emplace_back("build_time_min_ns", ps.build_time_min_ns);
      fields.emplace_back("build_time_mean_ns",
                          ps.build_time_sum_ns / ps.count);
      fields.emplace_back("build_time_max_ns", ps.build_time_max_ns);
      fields.emplace_back("delay_mean_ns", ps.delay_sum_ns / count);
      fields.emplace_back("delay_max_ns", ps.delay_max_ns);
    }
    m_monitor->QueueMetric("tsbuilder_status", {{"host", m_hostname}},
                           std::move(fields));
  }
  m_publish_stats = {};

  m_tasks.add([this] { report_status(); }, now + interval);
}
