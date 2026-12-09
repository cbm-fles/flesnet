/* Copyright (C) 2025 FIAS, Goethe-Universität Frankfurt am Main
   SPDX-License-Identifier: GPL-3.0-only
   Authors: Dirk Hutter, Jan de Cuveland */
#pragma once

#include "Channel.hpp"
#include "Monitor.hpp"
#include "Parameters.hpp"
#include "RingMirror.hpp"
#include "Scheduler.hpp"
#include "StHandle.hpp"
#include "StSender.hpp"
#include "SubTimeslice.hpp"
#include "cri_device.hpp"
#include "pgen_channel.hpp"
#include "replay_channel.hpp"
#include <boost/interprocess/interprocess_fwd.hpp>
#include <csignal>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <sys/types.h>
#include <vector>

using fles::tsb::SenderInfo;

/// %StBuilder base class.
class StBuilder {
public:
  StBuilder(volatile sig_atomic_t* signal_status,
            cbm::Monitor* monitor,
            SenderInfo sender_info,
            StSender& st_sender,
            bool device_autodetect,
            pci_addr device_address,
            std::string shm_id,
            uint32_t pgen_channels,
            int64_t pgen_microslice_duration_ns,
            size_t pgen_microslice_size,
            uint32_t pgen_flags,
            cri::ReplayParameters replay,
            int64_t timeslice_duration_ns,
            int64_t timeout_ns,
            size_t data_buffer_size,
            size_t desc_buffer_size,
            int64_t overlap_before_ns,
            int64_t overlap_after_ns,
            size_t aggregation_buffer_size);

  StBuilder(const StBuilder&) = delete;
  void operator=(const StBuilder&) = delete;

  ~StBuilder();

  void run();

  [[nodiscard]] std::span<std::byte> get_memory_region() const;

private:
  struct AggregationAllocation {
    size_t offset = 0;
    size_t size = 0;
  };

  // Per-subtimeslice bookkeeping for the window between announcing a
  // subtimeslice and the builder confirming it. `completed` tracks the
  // confirmation; `allocation` holds the aggregation buffer slot to free on
  // confirmation (size 0 if no slot is held, e.g. in non-aggregation mode).
  struct SubtimesliceState {
    bool completed = false;
    AggregationAllocation allocation;
  };

  void create_mirror(std::span<const std::span<const std::byte>> rings);
  void handle_completions();
  [[nodiscard]] bool replay_finished(uint64_t ts_start_time) const;
  void wait_for_completions();
  void provide_subtimeslice(std::vector<Channel::State> const& states,
                            uint64_t start_time,
                            uint64_t duration);
  [[nodiscard]] std::optional<AggregationAllocation>
  try_allocate_aggregation_slot(size_t size);
  void release_aggregation_slot(const AggregationAllocation& allocation);

  volatile std::sig_atomic_t* m_signal_status;
  std::string m_shm_id;

  // Timing configuration
  int64_t m_timeslice_duration_ns;
  int64_t m_timeout_ns;
  int64_t m_overlap_before_ns;
  int64_t m_overlap_after_ns;

  std::vector<std::unique_ptr<cri::cri_device>> m_cris;
  std::vector<cri::cri_channel*> m_cri_channels;
  std::vector<std::unique_ptr<cri::pgen_channel>> m_pgen_channels;
  std::vector<std::unique_ptr<cri::replay_channel>> m_replay_channels;
  /// The software channels (pattern generators and replays), for monitoring
  std::vector<cri::sw_dma_channel*> m_sw_channels;
  std::unique_ptr<boost::interprocess::managed_shared_memory> m_shm;
  std::unique_ptr<RingMirror> m_mirror; ///< ring buffers mapped twice
  std::vector<std::unique_ptr<Channel>> m_channels;

  std::vector<std::byte> m_aggregation_buffer;
  std::map<size_t, size_t> m_aggregation_free_chunks;
  size_t m_aggregation_allocation_failures = 0;
  size_t m_reported_aggregation_failures = 0;

  std::map<uint64_t, SubtimesliceState> m_subtimeslices;

  size_t m_timeslice_count = 0;  ///< total number of processed timeslices
  size_t m_component_count = 0;  ///< total number of processed components
  size_t m_microslice_count = 0; ///< total number of processed microslices
  size_t m_data_bytes = 0;       ///< total number of processed content bytes
  size_t m_timeslice_incomplete_count = 0; ///< number of incomplete timeslices
  uint64_t m_reported_skipped_microslices = 0;

  void report_status();

  cbm::Monitor* m_monitor = nullptr; ///< not owned
  SenderInfo m_sender_info;

  Scheduler m_tasks;

  StSender& m_st_sender;
};
