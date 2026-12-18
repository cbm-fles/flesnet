// Copyright 2021 Jan de Cuveland <cmail@cuveland.de>
/// \file
/// \brief Defines the fles::AutoSource template class.
#pragma once

#include "AggregatingSource.hpp"
#include "ArchiveDescriptor.hpp"
#include "InputArchive.hpp"
#include "InputArchiveLoop.hpp"
#include "InputArchiveSequence.hpp"
#include "ItemWorkerProtocol.hpp"
#include "MergingSource.hpp"
#include "Source.hpp"
#include "Subscriber.hpp"
#include "System.hpp"
#include "TimesliceBuilder.hpp"
#include "TimesliceReceiver.hpp"
#include "Utility.hpp"

#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace fles {

/**
 * \brief Find the files matching a path with wildcards and the sequence
 * placeholder.
 *
 * The placeholder "%n" of a file sequence (see OutputArchiveSequence) is
 * expanded to its first value "0000" before glob'ing and restored in the
 * results. This will not work if the path contains both the placeholder and
 * the string "0000". Nonexistent files are caught at this stage by glob()
 * throwing a runtime_error.
 */
inline std::vector<std::string> glob_file_paths(const std::string& file_path) {
  auto paths = system::glob(replace_all_copy(file_path, "%n", "0000"));
  if (file_path.find("%n") != std::string::npos) {
    for (auto& path : paths) {
      replace_all(path, "0000", "%n");
    }
  }
  return paths;
}

/**
 * \brief The AutoSource base class implements the generic
 * item-based input interface. It is a wrapper around the actual source
 * classes and provides convenience functions for flexible initialization of
 * different source classes through locator strings.
 *
 * This class creates internally one or more Source objects of the
 * following types:
 * - InputArchive
 * - InputArchiveSequence
 * - Subscriber
 *
 * If there is more than one Source object, these objects are handed
 * over to an instance of the MergingSource class, which internally merges data
 * from the sources in ascending order of item index. <b>Note that this
 * merging is a debugging feature that will generally not be available in online
 * operation.</b>
 *
 * The list of locator strings is parsed according to the following rules:
 * - Each provided locator string corresponds to at least one Source
 * object.
 * - If the string starts with `tcp://`, it is considered an address string used
 * to initialize a Subscriber object.
 * - If the string starts with `msa://` (timeslices only), the path names
 * microslice archives, one per input channel, from which a TimesliceBuilder
 * builds the timeslices. The query parameters `duration`, `overlap_before`,
 * `overlap_after` or `overlap` (with suffix ns, us, ms, s) and `start`
 * (nanoseconds or ISO 8601) set its parameters.
 * - If the string starts with `file://` or does not contain `://` at all, it is
 * considered a local filepath. The filepath may be relative or absolute, and it
 * may contain standard wildcard characters and patterns as understood by the
 * POSIX glob() function. It may also contain the special string `"%%n"` as a
 * placeholder for the file sequence number (starting at `"0000"`) as generated
 * by the OutputArchiveSequence class.
 * - Glob patterns in the filepath are expanded at initialization, resulting in
 * a list of filepaths. If the original filepath contains a `"%%n"` placeholder,
 * a separate InputArchiveSequence instance is created for each
 * resulting filepath. If there is no `%n` placeholder, the resulting filepaths
 * are handed over collectively to a InputArchiveSequence instance for
 * sequential input, or, if there is only a single resulting filepath, a
 * InputArchive instance.
 *
 * ## Examples
 * \code
 * 1. AutoSource("example.tsa")
 * 2. AutoSource("example_%n.tsa")
 * 3. AutoSource("*.tsa")
 * 4. AutoSource("tcp://localhost:5556")
 * 5. AutoSource("example_node?_%n.tsa")
 * 6. AutoSource({"example0.tsa", "example1.tsa"})
 * 7. AutoSource("{example0.tsa,example1.tsa}")
 * \endcode
 *
 * These examples will result in the creation of the following objects:
 * 1. A single InputArchive
 * 2. A single InputArchiveSequence
 * 3. A single InputArchiveSequence (if the`"*"` wildcard expands to
 *    more than one instance)
 * 4. A single Subscriber
 * 5. A MergingSource containing InputArchiveSequence objects (if the
 *    `"?"` wildcard expands to more than one instance)
 * 6. A MergingSource containing two InputArchive objects
 * 7. A single InputArchiveSequence

 */
template <class Base, class Storable, class View, ArchiveType archive_type>
class AutoSource : public Source<Base> {
public:
  /**
   * \brief Construct an AutoSource object and initialize the
   * actual source class(es).
   *
   * \param locator The address of the input source(s) to read data from as a
   * string. Semicolon (";") characters in the string are treated as separators.
   */
  AutoSource(const std::string& locator) {
    // As a first step, treat ";" characters in the locator string as separators
    init(split(locator, ";"));
  }

  /**
   * \brief Construct an AutoSource object and initialize the
   * actual source class(es).
   *
   * \param locators The address(es) of the input source(s) to read data from as
   * a vector of strings. No special treatment of the semicolon (";") character.
   */
  AutoSource(const std::vector<std::string>& locators) { init(locators); }

  /// Delete copy constructor (non-copyable).
  AutoSource(const AutoSource&) = delete;
  /// Delete assignment operator (non-copyable).
  void operator=(const AutoSource&) = delete;

  /**
   * \brief Return the end-of-stream state of the source.
   *
   * \return Returns true if all managed sources are in the end-of-stream state,
   * false otherwise.
   */
  [[nodiscard]] bool eos() const override { return source_->eos(); }

  /**
   * \brief Install a callback invoked on every connection state change of an
   * underlying shared memory source.
   *
   * Must be called before the first call to get(). Sources that do not
   * maintain a connection, such as file archives, ignore this.
   */
  void set_state_callback(ItemWorker::StateCallback callback) {
    for (auto* receiver : item_receivers_) {
      receiver->set_state_callback(callback);
    }
  }

  /// Connection states of the underlying shared memory sources, if any.
  [[nodiscard]] std::vector<ConnectionState> connection_states() const {
    std::vector<ConnectionState> states;
    states.reserve(item_receivers_.size());
    for (const auto* receiver : item_receivers_) {
      states.push_back(receiver->connection_state());
    }
    return states;
  }

  ~AutoSource() override = default;

private:
  using TInputArchive = InputArchive<Base, Storable, archive_type>;
  using TInputArchiveLoop = InputArchiveLoop<Base, Storable, archive_type>;
  using TInputArchiveSequence =
      InputArchiveSequence<Base, Storable, archive_type>;

  std::unique_ptr<Source<Base>> source_;

  /// Non-owning pointers to the sources created for the "shm" scheme
  std::vector<Receiver<Base, View>*> item_receivers_;

  void init(const std::vector<std::string>& locators) {
    std::vector<std::unique_ptr<Source<Base>>> sources;

    for (const auto& locator : locators) {
      // If locator has no full URI pattern, everything is in "uri.path"
      UriComponents uri{locator};

      if (uri.scheme == "file" || uri.scheme.empty()) {
        uint64_t cycles = 1;
        for (auto& [key, value] : uri.query_components) {
          if (key == "cycles") {
            cycles = stoull(value);
          } else {
            throw std::runtime_error(
                "query parameter not implemented for scheme file: " + key);
          }
        }
        const auto file_path = uri.authority + uri.path;

        // Find pathnames matching a pattern.
        //
        // The sequence number placeholder "%n" is expanded to the first valid
        // value of "0000" before glob'ing and replaced back afterwards. This
        // will not work if the pathname contains both the placeholder and the
        // string "0000". Nonexistant files are caught already at this stage by
        // glob() throwing a runtime_error.
        auto paths = system::glob(replace_all_copy(file_path, "%n", "0000"));
        if (file_path.find("%n") != std::string::npos) {
          for (auto& path : paths) {
            replace_all(path, "0000", "%n");
            std::unique_ptr<Source<Base>> source =
                std::make_unique<TInputArchiveSequence>(path);
            sources.emplace_back(std::move(source));
          }
        } else {
          if (paths.size() == 1) {
            if (cycles == 1) {
              std::unique_ptr<Source<Base>> source =
                  std::make_unique<TInputArchive>(paths.front());
              sources.emplace_back(std::move(source));
            } else {
              std::unique_ptr<Source<Base>> source =
                  std::make_unique<TInputArchiveLoop>(paths.front(), cycles);
              sources.emplace_back(std::move(source));
            }
          } else if (paths.size() > 1) {
            std::unique_ptr<Source<Base>> source =
                std::make_unique<TInputArchiveSequence>(paths);
            sources.emplace_back(std::move(source));
          }
        }

      } else if (uri.scheme == "tcp") {
        uint32_t hwm = 1;
        for (auto& [key, value] : uri.query_components) {
          if (key == "hwm") {
            hwm = stou(value);
          } else {
            throw std::runtime_error(
                "query parameter not implemented for scheme " + uri.scheme +
                ": " + key);
          }
        }
        const auto address = uri.scheme + "://" + uri.authority;
        std::unique_ptr<Source<Base>> source =
            std::make_unique<Subscriber<Base, Storable>>(address, hwm);
        sources.emplace_back(std::move(source));

      } else if (uri.scheme == "msa") {
        if constexpr (!std::is_same<Base, Timeslice>::value) {
          throw std::runtime_error(
              "scheme msa is only available for timeslices");
        } else {
          sources.emplace_back(make_timeslice_builder(uri));
        }
      } else if (uri.scheme == "shm") {
        if constexpr (!std::is_same<View, TimesliceView>::value) {
          throw std::runtime_error(
              "scheme shm is only available for timeslices");
        }
        WorkerParameters param{1, 0, WorkerQueuePolicy::QueueAll, 0,
                               "AutoSource at PID " +
                                   std::to_string(system::current_pid())};
        for (auto& [key, value] : uri.query_components) {
          if (key == "stride") {
            param.stride = std::stoull(value);
            if (param.stride == 0) {
              throw std::runtime_error(
                  "invalid value for query parameter stride: " + value);
            }
          } else if (key == "offset") {
            param.offset = std::stoull(value);
          } else if (key == "queue") {
            static const std::map<std::string, WorkerQueuePolicy> queue_map = {
                {"all", WorkerQueuePolicy::QueueAll},
                {"one", WorkerQueuePolicy::PrebufferOne},
                {"skip", WorkerQueuePolicy::Skip}};
            param.queue_policy = queue_map.at(value);
          } else if (key == "group") {
            param.group_id = std::stoull(value);
          } else if (key == "window") {
            param.window = std::stoull(value);
            if (param.window == 0) {
              throw std::runtime_error(
                  "invalid value for query parameter window: " + value);
            }
          } else {
            throw std::runtime_error(
                "query parameter not implemented for scheme " + uri.scheme +
                ": " + key);
          }
        }
        const auto ipc_identifier = uri.authority + uri.path;
        auto receiver =
            std::make_unique<Receiver<Base, View>>(ipc_identifier, param);
        item_receivers_.push_back(receiver.get());
        std::unique_ptr<Source<Base>> source = std::move(receiver);
        sources.emplace_back(std::move(source));

      } else {
        throw std::runtime_error("scheme not implemented: " + uri.scheme);
      }
    }

    if (sources.size() == 1) {
      source_ = std::move(sources.front());
    } else if (sources.size() > 1) {
      source_ =
          std::make_unique<AggregatingSource<Source<Base>>>(std::move(sources));
    }
  }

  /// Build timeslices from the microslice archives named by an msa locator
  static std::unique_ptr<Source<Base>>
  make_timeslice_builder(const UriComponents& uri) {
    TimesliceBuilderParameters parameters;
    for (auto& [key, value] : uri.query_components) {
      if (key == "duration") {
        const int64_t duration_ns = parse_nanoseconds(value);
        if (duration_ns <= 0) {
          throw std::invalid_argument(
              "timeslice duration must be greater than 0: " + value);
        }
        parameters.duration_ns = static_cast<uint64_t>(duration_ns);
      } else if (key == "overlap_before") {
        parameters.overlap_before_ns = parse_nanoseconds(value);
      } else if (key == "overlap_after") {
        parameters.overlap_after_ns = parse_nanoseconds(value);
      } else if (key == "overlap") {
        parameters.overlap_before_ns = parse_nanoseconds(value);
        parameters.overlap_after_ns = parameters.overlap_before_ns;
      } else if (key == "start") {
        const int64_t start_ns = system::parse_time_point_ns(value);
        if (start_ns < 0) {
          throw std::invalid_argument("start time must not be negative: " +
                                      value);
        }
        parameters.start_time_ns = static_cast<uint64_t>(start_ns);
      } else {
        throw std::runtime_error(
            "query parameter not implemented for scheme msa: " + key);
      }
    }
    using TMicrosliceArchive = InputArchive<Microslice, StorableMicroslice,
                                            ArchiveType::MicrosliceArchive>;
    using TMicrosliceArchiveSequence =
        InputArchiveSequence<Microslice, StorableMicroslice,
                             ArchiveType::MicrosliceArchive>;
    std::vector<std::unique_ptr<MicrosliceSource>> microslice_sources;
    for (const auto& path : glob_file_paths(uri.authority + uri.path)) {
      if (path.find("%n") != std::string::npos) {
        microslice_sources.emplace_back(
            std::make_unique<TMicrosliceArchiveSequence>(path));
      } else {
        microslice_sources.emplace_back(
            std::make_unique<TMicrosliceArchive>(path));
      }
    }
    return std::make_unique<TimesliceBuilder>(std::move(microslice_sources),
                                              parameters);
  }

  Base* do_get() override { return source_->get().release(); }
};

} // namespace fles
