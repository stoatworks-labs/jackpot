// SPDX-License-Identifier: MIT
// The demo has no Resolume preset folder to write into, so the wasm links this
// in place of source/ArenaPresets.cpp: installBundled does nothing here.
#include "ArenaPresets.h"
namespace stoatworks { namespace arena_presets { void installBundled( LogFn ) {} } }
