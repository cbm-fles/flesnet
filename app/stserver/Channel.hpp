/* Copyright (C) 2025 FIAS, Goethe-Universität Frankfurt am Main
   SPDX-License-Identifier: GPL-3.0-only
   Authors: Dirk Hutter, Jan de Cuveland */
#pragma once

#include "ComponentWindow.hpp"
#include "MicrosliceDescriptor.hpp"
#include "RingBufferView.hpp"
#include "StHandle.hpp"
#include "SubTimeslice.hpp"
#include "dma_channel.hpp"
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

class Channel {
public:
  Channel(cri::basic_dma_channel* dma_channel,
          std::span<fles::MicrosliceDescriptor> desc_buffer,
          std::span<uint8_t> data_buffer,
          fles::MicrosliceDescriptor* desc_mirror,
          uint8_t* data_mirror,
          uint64_t overlap_before_ns,
          uint64_t overlap_after_ns,
          std::string name);

  using State = fles::ComponentAvailability;

  void ack_before(uint64_t time);

  State check_availability(uint64_t start_time, uint64_t duration);

  StComponentHandle get_descriptor(uint64_t start_time, uint64_t duration);

  struct Monitoring {
    float desc_buffer_utilization{};
    float data_buffer_utilization{};
    std::optional<int64_t> latest_microslice_time_ns;
  };

  [[nodiscard]] Monitoring get_monitoring() const;
  [[nodiscard]] const std::string& name() const { return m_name; }

private:
  cri::basic_dma_channel* m_dma_channel;

  uint64_t m_overlap_before_ns;
  uint64_t m_overlap_after_ns;

  std::string m_name;

  std::unique_ptr<RingBufferView<fles::MicrosliceDescriptor, false>>
      m_desc_buffer;
  std::unique_ptr<RingBufferView<uint8_t, false>> m_data_buffer;

  // The buffers mapped twice in a row (see RingMirror), or nullptr
  fles::MicrosliceDescriptor* m_desc_mirror;
  uint8_t* m_data_mirror;

  uint64_t m_read_index = 0; // hardware value is also initialized to 0

  [[nodiscard]] fles::ComponentWindow window(uint64_t start_time,
                                             uint64_t duration) const {
    return fles::component_window(start_time, duration, m_overlap_before_ns,
                                  m_overlap_after_ns);
  }

  void set_read_index(uint64_t desc_read_index);
};
