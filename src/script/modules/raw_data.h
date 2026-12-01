// RawData: a buffer of bytes, for binary files (M5.1). Fourfold's own,
// modeled on command-line MiniScript's and keeping its API, so scripts work
// alike in both: `new RawData`, then `resize` (or `len = n`), the typed
// accessors (`byte`/`setByte` ... `double`/`setDouble`, `utf8`/`setUtf8`),
// and `littleEndian`.
//
// An instance is a map whose `__isa` is the frozen class map and whose
// `_handle` is a handle (Value::NewHandle) to the bytes. Every handle is
// checked against the live buffers before use, so a script that points
// `_handle` at anything else gets an empty buffer, never a misread one.
//
// Buffers live outside MS2's heap, but each handle tells MS2 its buffer's
// size, so the bytes count toward the run's memory limit like any other
// value's. Each buffer is also capped at the per-file limit (ScriptBudget).
#pragma once

#include <cstddef>
#include <string>

#include "../ms2.h"

namespace fourfold {

struct Run;

// A new instance holding `bytes`; an error value if it's over the
// per-buffer limit.
MiniScript::Value newRawData(Run& run, std::string bytes);

// The bytes of a RawData instance (empty if it has no buffer yet), or null if
// `v` isn't one.
const std::string* rawDataBytes(MiniScript::Value v);

// Whether `v` is a RawData instance (its `__isa` is the class).
bool isRawData(MiniScript::Value v);

}  // namespace fourfold
