#include "runtime/rollback.h"

#include "runtime/introspect.h"
#include "runtime/runtime.h"

namespace poyopc::rt {

bool RestoreSnapshot(Engine& engine, SnapshotStore& store, int64_t frame, SnapshotStore::Changed* changed) noexcept {
    SnapshotStore::Changed c;
    if (!store.Restore(frame, &c)) return false;
    static_cast<Runtime&>(engine).InvalidateGranules(c.offsets, c.count, SnapshotStore::kGranule);
    if (changed) *changed = c;
    return true;
}

EngineStats GetEngineStats(const Engine& engine) noexcept {
    const Runtime& r = static_cast<const Runtime&>(engine);
    const EngineCounters c = r.counters();
    EngineStats s;
    s.native = r.native();
    s.nativeRegions = c.nativeRegions;
    s.irRegions = c.irRegions;
    s.invalidated = c.invalidated;
    s.reclaims = c.reclaims;
    s.irFallbacks = c.irFallbacks;
    s.shrinks = c.shrinks;
    s.worldStops = c.worldStops;
    s.framesRewritten = c.framesRewritten;
    s.lastWorldStopNs = c.lastWorldStopNs;
    s.maxWorldStopNs = c.maxWorldStopNs;
    return s;
}

}  // namespace poyopc::rt
