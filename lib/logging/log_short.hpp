// Copyright 2026 Jan de Cuveland <cmail@cuveland.de>
/// \file
/// \brief Short names for the format-style log calls of log.hpp.
///
/// INFO("{} hits in {}", n, det) is L_(info, ...), and TS_INFO(id, "Released")
/// is L_TS(info, id, ...). Other libraries define names like DEBUG as well,
/// so this header is for source files, not for headers that others include.
#pragma once

#include "log.hpp"

#define TRACE(...) L_(trace, __VA_ARGS__)
#define DEBUG(...) L_(debug, __VA_ARGS__)
#define STATUS(...) L_(status, __VA_ARGS__)
#define INFO(...) L_(info, __VA_ARGS__)
#define WARN(...) L_(warning, __VA_ARGS__)
#define ERROR(...) L_(error, __VA_ARGS__)
#define FATAL(...) L_(fatal, __VA_ARGS__)

#define TS_TRACE(id, ...) L_TS(trace, id, __VA_ARGS__)
#define TS_DEBUG(id, ...) L_TS(debug, id, __VA_ARGS__)
#define TS_STATUS(id, ...) L_TS(status, id, __VA_ARGS__)
#define TS_INFO(id, ...) L_TS(info, id, __VA_ARGS__)
#define TS_WARN(id, ...) L_TS(warning, id, __VA_ARGS__)
#define TS_ERROR(id, ...) L_TS(error, id, __VA_ARGS__)
#define TS_FATAL(id, ...) L_TS(fatal, id, __VA_ARGS__)
