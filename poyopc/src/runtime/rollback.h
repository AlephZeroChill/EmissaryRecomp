// PoyoPC runtime: rollback snapshots with compiled code kept coherent. SnapshotStore::Restore writes guest memory
// directly (no store policy), so code it rewrites must be dropped explicitly: RestoreSnapshot restores and then
// invalidates every granule the restore changed (one lock for the whole list; granules on pages without compiled code
// cost one policy-byte test each). Embedders that drive SnapshotStore themselves call Engine::InvalidateRange for
// each Changed offset (64 bytes) instead.
#pragma once

#include "mem/snapshot.h"
#include "poyopc/engine.h"

#include <cstdint>

namespace poyopc::rt {

// Rewinds `store`'s memory (the engine's GuestMemory) to `frame` and drops compiled code that decoded any changed
// byte. False (nothing done) if the frame is not retained. Between runs only, like SnapshotStore::Restore.
bool RestoreSnapshot(Engine& engine, SnapshotStore& store, int64_t frame,
                     SnapshotStore::Changed* changed = nullptr) noexcept;

}  // namespace poyopc::rt
