// Copyright 2026 Jan de Cuveland <cmail@cuveland.de>
#define BOOST_TEST_MODULE test_ComponentSelector
#include <boost/test/unit_test.hpp>

#include "ComponentSelector.hpp"
#include "StorableMicroslice.hpp"
#include <deque>
#include <memory>
#include <vector>

using fles::ComponentSelector;
using State = fles::ComponentSelector::State;

namespace {

std::vector<fles::MicrosliceDescriptor>
descriptors(uint64_t first_idx, uint64_t count, uint64_t step) {
  std::vector<fles::MicrosliceDescriptor> v(count);
  for (uint64_t i = 0; i < count; ++i) {
    v[i].idx = first_idx + i * step;
  }
  return v;
}

// Without overlaps, the window of the timeslice [start, start + duration) is
// that range itself, so the tests below can place it freely
constexpr ComponentSelector no_overlap{0, 0};

} // namespace

BOOST_AUTO_TEST_CASE(window_test) {
  constexpr ComponentSelector s{100, 200};
  auto w = s.window(4000, 1000);
  BOOST_CHECK_EQUAL(w.begin_ns, 3900);
  BOOST_CHECK_EQUAL(w.end_ns, 5200);

  // the window cannot begin before time zero
  BOOST_CHECK_EQUAL(s.window(50, 1000).begin_ns, 0);
  BOOST_CHECK_EQUAL(s.window(100, 1000).begin_ns, 0);
  BOOST_CHECK_EQUAL(s.window(101, 1000).begin_ns, 1);

  // negative overlaps shrink the window
  constexpr ComponentSelector n{-100, 50};
  w = n.window(4000, 1000);
  BOOST_CHECK_EQUAL(w.begin_ns, 4100);
  BOOST_CHECK_EQUAL(w.end_ns, 5050);
  constexpr ComponentSelector m{150, -100};
  w = m.window(4000, 1000);
  BOOST_CHECK_EQUAL(w.begin_ns, 3850);
  BOOST_CHECK_EQUAL(w.end_ns, 4900);
}

BOOST_AUTO_TEST_CASE(earliest_start_test) {
  // the inverse of the window begin
  constexpr ComponentSelector s{100, 200};
  BOOST_CHECK_EQUAL(s.earliest_start(3900), 4000);
  BOOST_CHECK_EQUAL(s.window_begin(s.earliest_start(3900)), 3900);
  constexpr ComponentSelector n{-100, 200};
  BOOST_CHECK_EQUAL(n.earliest_start(4100), 4000);
  BOOST_CHECK_EQUAL(n.earliest_start(50), 0);
}

BOOST_AUTO_TEST_CASE(availability_test) {
  // microslices starting at 1000, 1100, ..., 2000
  auto v = descriptors(1000, 11, 100);
  std::vector<fles::MicrosliceDescriptor> empty;

  BOOST_CHECK(no_overlap.check_availability(empty.begin(), empty.end(), 1200,
                                            300) == State::TryLater);

  // window starts before the first microslice
  BOOST_CHECK(no_overlap.check_availability(v.begin(), v.end(), 999, 501) ==
              State::Failed);
  // window starts exactly at the first microslice
  BOOST_CHECK(no_overlap.check_availability(v.begin(), v.end(), 1000, 500) ==
              State::Ok);

  // a microslice starting at or after the window end is needed
  BOOST_CHECK(no_overlap.check_availability(v.begin(), v.end(), 1200, 801) ==
              State::TryLater);
  BOOST_CHECK(no_overlap.check_availability(v.begin(), v.end(), 1200, 800) ==
              State::Ok);
  BOOST_CHECK(no_overlap.check_availability(v.begin(), v.end(), 1200, 799) ==
              State::Ok);

  // the overlaps extend the window
  constexpr ComponentSelector s{100, 100};
  BOOST_CHECK(s.check_availability(v.begin(), v.end(), 1100, 400) == State::Ok);
  BOOST_CHECK(s.check_availability(v.begin(), v.end(), 1099, 400) ==
              State::Failed);
  BOOST_CHECK(s.check_availability(v.begin(), v.end(), 1500, 400) == State::Ok);
  BOOST_CHECK(s.check_availability(v.begin(), v.end(), 1501, 400) ==
              State::TryLater);
}

BOOST_AUTO_TEST_CASE(find_component_test) {
  auto v = descriptors(1000, 11, 100);

  // the microslice covering the window start and all up to the end
  auto [first, last] = no_overlap.find_component(v.begin(), v.end(), 1250, 350);
  BOOST_CHECK_EQUAL(first->idx, 1200);
  BOOST_CHECK_EQUAL(last->idx, 1600);
  BOOST_CHECK_EQUAL(std::distance(first, last), 4);

  // boundaries falling on microslice starts
  std::tie(first, last) =
      no_overlap.find_component(v.begin(), v.end(), 1200, 450);
  BOOST_CHECK_EQUAL(first->idx, 1200);
  BOOST_CHECK_EQUAL(last->idx, 1700);

  BOOST_CHECK_THROW(
      (void)no_overlap.find_component(v.begin(), v.end(), 999, 501),
      std::out_of_range);
  // the range ends at the newest microslice when it starts exactly at the
  // window end, and there is no end beyond that
  std::tie(first, last) =
      no_overlap.find_component(v.begin(), v.end(), 1200, 800);
  BOOST_CHECK_EQUAL(last->idx, 2000);
  BOOST_CHECK_THROW(
      (void)no_overlap.find_component(v.begin(), v.end(), 1200, 801),
      std::out_of_range);

  // with overlaps
  constexpr ComponentSelector s{100, 100};
  std::tie(first, last) = s.find_component(v.begin(), v.end(), 1350, 250);
  BOOST_CHECK_EQUAL(first->idx, 1200);
  BOOST_CHECK_EQUAL(last->idx, 1700);
}

BOOST_AUTO_TEST_CASE(find_ack_point_test) {
  auto v = descriptors(1000, 11, 100);

  // the last microslice starting at or before the window begin is kept
  BOOST_CHECK_EQUAL(no_overlap.find_ack_point(v.begin(), v.end(), 1250)->idx,
                    1200);
  BOOST_CHECK_EQUAL(no_overlap.find_ack_point(v.begin(), v.end(), 1200)->idx,
                    1200);
  // nothing to release
  BOOST_CHECK(no_overlap.find_ack_point(v.begin(), v.end(), 500) == v.begin());
  // everything older than the newest microslice is released
  BOOST_CHECK_EQUAL(no_overlap.find_ack_point(v.begin(), v.end(), 5000)->idx,
                    2000);
  std::vector<fles::MicrosliceDescriptor> empty;
  BOOST_CHECK(no_overlap.find_ack_point(empty.begin(), empty.end(), 5) ==
              empty.end());

  // the overlap before is kept
  constexpr ComponentSelector s{100, 100};
  BOOST_CHECK_EQUAL(s.find_ack_point(v.begin(), v.end(), 1350)->idx, 1200);
  constexpr ComponentSelector n{-100, 200};
  BOOST_CHECK_EQUAL(n.find_ack_point(v.begin(), v.end(), 1350)->idx, 1400);
}

BOOST_AUTO_TEST_CASE(ack_point_matches_component_test) {
  // the ack point for a timeslice is the first microslice of its component,
  // so acknowledging up to a timeslice never removes data it needs
  auto v = descriptors(1000, 31, 100);
  for (const ComponentSelector s :
       {ComponentSelector{0, 0}, ComponentSelector{100, 100},
        ComponentSelector{150, -50}, ComponentSelector{-50, 150}}) {
    for (uint64_t start = 1200; start <= 3000; start += 50) {
      if (s.check_availability(v.begin(), v.end(), start, 200) != State::Ok) {
        continue;
      }
      auto [first, last] = s.find_component(v.begin(), v.end(), start, 200);
      BOOST_CHECK(s.find_ack_point(v.begin(), v.end(), start) == first);
    }
  }
}

BOOST_AUTO_TEST_CASE(projection_test) {
  // the functions work on any sequence that a projection maps to start times
  std::deque<std::unique_ptr<fles::StorableMicroslice>> q;
  for (uint64_t idx = 1000; idx <= 2000; idx += 100) {
    fles::MicrosliceDescriptor d = fles::MicrosliceDescriptor();
    d.idx = idx;
    q.push_back(
        std::make_unique<fles::StorableMicroslice>(d, std::vector<uint8_t>{}));
  }
  auto idx_of = [](const std::unique_ptr<fles::StorableMicroslice>& ms) {
    return ms->desc().idx;
  };

  BOOST_CHECK(no_overlap.check_availability(q.begin(), q.end(), 1250, 350,
                                            idx_of) == State::Ok);
  auto [first, last] =
      no_overlap.find_component(q.begin(), q.end(), 1250, 350, idx_of);
  BOOST_CHECK_EQUAL((*first)->desc().idx, 1200);
  BOOST_CHECK_EQUAL((*last)->desc().idx, 1600);
  BOOST_CHECK_EQUAL(
      (*no_overlap.find_ack_point(q.begin(), q.end(), 1450, idx_of))
          ->desc()
          .idx,
      1400);
}
