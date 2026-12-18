// Copyright 2026 Jan de Cuveland <cmail@cuveland.de>
/// \file
/// \brief Defines the fles::ComponentSelector class.
#pragma once

#include "MicrosliceDescriptor.hpp"
#include <algorithm>
#include <cstdint>
#include <iterator>
#include <stdexcept>
#include <utility>

namespace fles {

/// The default projection: the start time of a microslice descriptor.
struct MicrosliceIdx {
  uint64_t operator()(const MicrosliceDescriptor& d) const { return d.idx; }
};

/**
 * \brief Selects the microslices of a timeslice component from a time-ordered
 * microslice sequence.
 *
 * The component of a timeslice [start, start + duration) contains every
 * microslice that may hold data of this timeslice, i.e., microslices that cover
 * the window [start - overlap_before, start + duration + overlap_after).
 *
 * The member functions operate on a sequence [begin, end) of microslices
 * sorted by start time. An optional projection `idx_of` maps a sequence
 * element to its start time.
 *
 * Each overlap may be negative, as long as their sum is not.
 */
class ComponentSelector {
public:
  /// The time range [begin_ns, end_ns) of a component.
  struct Window {
    uint64_t begin_ns; ///< start time of the timeslice minus overlap before,
                       ///< at least 0
    uint64_t end_ns;   ///< end time of the timeslice plus overlap after
  };

  /// Whether a sequence of microslices can provide a component.
  enum class State {
    Ok,       ///< the component can be built from the sequence
    TryLater, ///< the sequence does not reach the end of the window yet
    Failed    ///< the sequence starts after the window begin, the component is
              ///< lost
  };

  constexpr ComponentSelector(int64_t overlap_before_ns,
                              int64_t overlap_after_ns)
      : overlap_before_ns_(overlap_before_ns),
        overlap_after_ns_(overlap_after_ns) {}

  [[nodiscard]] constexpr int64_t overlap_before_ns() const {
    return overlap_before_ns_;
  }
  [[nodiscard]] constexpr int64_t overlap_after_ns() const {
    return overlap_after_ns_;
  }

  /// The begin of the window of the timeslice starting at `start_ns`. The
  /// window cannot begin before time zero.
  [[nodiscard]] constexpr uint64_t window_begin(uint64_t start_ns) const {
    if (overlap_before_ns_ < 0) {
      return start_ns + static_cast<uint64_t>(-overlap_before_ns_);
    }
    const auto overlap = static_cast<uint64_t>(overlap_before_ns_);
    return start_ns > overlap ? start_ns - overlap : 0;
  }

  /// The window of the timeslice [start_ns, start_ns + duration_ns).
  [[nodiscard]] constexpr Window window(uint64_t start_ns,
                                        uint64_t duration_ns) const {
    // modulo arithmetic also covers a negative overlap after
    return {window_begin(start_ns),
            start_ns + duration_ns + static_cast<uint64_t>(overlap_after_ns_)};
  }

  /// The earliest timeslice start time whose window begins at or after
  /// `time_ns` (the inverse of window_begin()).
  [[nodiscard]] constexpr uint64_t earliest_start(uint64_t time_ns) const {
    if (overlap_before_ns_ >= 0) {
      return time_ns + static_cast<uint64_t>(overlap_before_ns_);
    }
    const auto overlap = static_cast<uint64_t>(-overlap_before_ns_);
    return time_ns > overlap ? time_ns - overlap : 0;
  }

  /**
   * \brief Check whether the microslices [begin, end) can provide the
   * component of the timeslice [start_ns, start_ns + duration_ns).
   *
   * The sequence can provide the component if it starts at or before the
   * window begin and reaches the window end: a microslice that starts at or
   * after the window end proves that no microslice of the window is still
   * missing. The component is then exactly what find_component() returns.
   */
  template <class Iter, class IdxOf = MicrosliceIdx>
  [[nodiscard]] State check_availability(Iter begin,
                                         Iter end,
                                         uint64_t start_ns,
                                         uint64_t duration_ns,
                                         IdxOf idx_of = IdxOf()) const {
    if (begin == end) {
      return State::TryLater;
    }
    const Window w = window(start_ns, duration_ns);
    if (w.begin_ns < idx_of(*begin)) {
      // the oldest microslice is younger than the first one we want
      return State::Failed;
    }
    if (w.end_ns > idx_of(*std::prev(end))) {
      // the youngest microslice starts within the window, more may follow
      return State::TryLater;
    }
    return State::Ok;
  }

  /**
   * \brief The microslices [first, last) of the component of the timeslice
   * [start_ns, start_ns + duration_ns).
   *
   * `first` is the last microslice starting at or before the window begin,
   * `last` is the first microslice starting at or after the window end. The
   * sequence must be able to provide the component (see
   * check_availability()), otherwise std::out_of_range is thrown.
   */
  template <class Iter, class IdxOf = MicrosliceIdx>
  [[nodiscard]] std::pair<Iter, Iter>
  find_component(Iter begin,
                 Iter end,
                 uint64_t start_ns,
                 uint64_t duration_ns,
                 IdxOf idx_of = IdxOf()) const {
    const Window w = window(start_ns, duration_ns);

    // first microslice > begin_ns
    Iter first = first_starting_after(begin, end, w.begin_ns, idx_of);
    if (first == begin || first == end) {
      throw std::out_of_range(
          "find_component: beginning of component out of range");
    }
    // last microslice <= begin_ns
    --first;

    // we want to include the last microslice < end_ns
    // so we search the iterator to the first microslice >= end_ns
    Iter last = first_starting_at_or_after(first, end, w.end_ns, idx_of);
    if (last == begin || last == end) {
      throw std::out_of_range("find_component: end of component out of range");
    }

    return {first, last};
  }

  /**
   * \brief The first microslice to keep so that the component of the
   * timeslice starting at `start_ns` and those of all later timeslices can
   * still be found.
   *
   * This is the microslice that find_component() returns as `first` for that
   * timeslice, or `begin` if there is none. Everything before it can be
   * released.
   */
  template <class Iter, class IdxOf = MicrosliceIdx>
  [[nodiscard]] Iter find_ack_point(Iter begin,
                                    Iter end,
                                    uint64_t start_ns,
                                    IdxOf idx_of = IdxOf()) const {
    Iter it = first_starting_after(begin, end, window_begin(start_ns), idx_of);
    return it == begin ? it : std::prev(it);
  }

private:
  int64_t overlap_before_ns_;
  int64_t overlap_after_ns_;

  // The first microslice with start_time > time_ns.
  // The microslice before it is the one covering time_ns.
  // find_component() and find_ack_point() both rely on this.
  template <class Iter, class IdxOf>
  static Iter
  first_starting_after(Iter begin, Iter end, uint64_t time_ns, IdxOf& idx_of) {
    return std::upper_bound(
        begin, end, time_ns,
        [&idx_of](uint64_t t, const auto& item) { return t < idx_of(item); });
  }

  // The first microslice with start_time >= time_ns.
  // The microslice before it is the last microslice with start_time < time_ns.
  template <class Iter, class IdxOf>
  static Iter first_starting_at_or_after(Iter begin,
                                         Iter end,
                                         uint64_t time_ns,
                                         IdxOf& idx_of) {
    return std::lower_bound(
        begin, end, time_ns,
        [&idx_of](const auto& item, uint64_t t) { return idx_of(item) < t; });
  }
};

} // namespace fles
