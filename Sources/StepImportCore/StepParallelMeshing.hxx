#pragma once

#include <pthread.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <pthread/qos.h>
#include <sys/sysctl.h>
#endif

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

// Bounded, deterministic parallel meshing of unique part definitions.
//
// This header is deliberately OpenCascade-free so the scheduling and budget
// rules can be tested without OCCT or Xcode. The importer supplies the
// per-definition mesh function; this file decides what runs where, how much
// each run may extract, and which result or error is reported.
//
// Contract with the caller:
// - Definitions are indexed in first-occurrence order, which is the order the
//   serial importer meshed them in.
// - Definitions that share any OCCT sub-shape (face or edge TShape) must be
//   in the same group. A group is meshed serially, in index order, by one
//   worker, so no two threads ever write triangulation onto the same shape.
// - The mesh function must not touch shared OCAF/XCAF document state. Names,
//   shapes, and colors are resolved on the calling thread before meshing.
//
// Guarantees:
// - The returned vector is in index order and is identical to what the serial
//   importer produced: OCCT's mesh of a shape does not depend on the budget,
//   and every budget check the serial loop made is re-made, in the same order
//   and against the same running total, by the in-order commit.
// - A model that fits the budget always succeeds. A model that does not fit
//   always fails with PreviewLimitExceeded (retryable at a coarser tier). When
//   a model has several independent problems, which message is reported can
//   differ from the serial importer, never whether the attempt fails.
namespace stepviewer::mesh {

class PreviewLimitExceeded final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Above four workers the per-part speedup flattens on the local corpus while
// peak memory (one in-flight OCCT mesher working set per worker) keeps rising
// against the helper's resident cap.
constexpr unsigned kMaximumMeshThreads = 4;

// Secondary threads on macOS default to a 512 KB stack. OCCT's mesher runs on
// the main thread's 8 MB today, so workers get the same.
constexpr size_t kMeshWorkerStackBytes = 8u * 1'024u * 1'024u;

inline unsigned PerformanceCoreCount() {
#if defined(__APPLE__)
    for (const char *key : {"hw.perflevel0.logicalcpu", "hw.activecpu"}) {
        int value = 0;
        size_t size = sizeof(value);
        if (sysctlbyname(key, &value, &size, nullptr, 0) == 0 && value > 0) {
            return static_cast<unsigned>(value);
        }
    }
#endif
    const long online = sysconf(_SC_NPROCESSORS_ONLN);
    return online > 0 ? static_cast<unsigned>(online) : 1u;
}

// One performance core is always left for Finder and the rest of the system.
// Efficiency cores are not counted: a mesh worker parked on an E-core finishes
// last and holds up the in-order commit.
inline unsigned MeshThreadCount(unsigned performanceCores, unsigned definitionCount) {
    const unsigned spare = performanceCores > 1 ? performanceCores - 1 : 1u;
    const unsigned useful = std::max(1u, definitionCount);
    return std::clamp(std::min(spare, useful), 1u, kMaximumMeshThreads);
}

// Runs body(index) for every index in [0, count) on at most `threads` threads,
// including the calling thread. Indices are handed out in ascending order. The
// body must not throw. If a helper thread cannot be created the remaining
// threads (at least the caller) still finish all of the work.
inline void ParallelForEachIndex(size_t count,
                                 unsigned threads,
                                 const std::function<void(size_t)> &body) {
    if (count == 0) return;
    std::atomic<size_t> next{0};
    const auto drain = [&]() {
        for (;;) {
            const size_t index = next.fetch_add(1, std::memory_order_relaxed);
            if (index >= count) return;
            body(index);
        }
    };
    const size_t helperCount = std::min<size_t>(std::max(1u, threads), count) - 1;
    if (helperCount == 0) {
        drain();
        return;
    }

    using Drain = std::remove_const_t<decltype(drain)>;
    struct Entry {
        static void *Run(void *context) {
            (*static_cast<const Drain *>(context))();
            return nullptr;
        }
    };

    pthread_attr_t attributes;
    const bool hasAttributes = pthread_attr_init(&attributes) == 0;
    if (hasAttributes) {
        pthread_attr_setstacksize(&attributes, kMeshWorkerStackBytes);
#if defined(__APPLE__)
        // Inherit the import's QoS so a utility-class import never competes
        // with the user's foreground work at a higher class.
        pthread_attr_set_qos_class_np(&attributes, qos_class_self(), 0);
#endif
    }
    std::vector<pthread_t> helpers;
    helpers.reserve(helperCount);
    for (size_t helper = 0; helper < helperCount; ++helper) {
        pthread_t thread;
        if (pthread_create(&thread, hasAttributes ? &attributes : nullptr, &Entry::Run,
                           const_cast<Drain *>(&drain)) != 0) {
            break;
        }
        helpers.push_back(thread);
    }
    if (hasAttributes) pthread_attr_destroy(&attributes);
    drain();
    for (pthread_t thread : helpers) pthread_join(thread, nullptr);
}

// Size of a finished definition mesh, in the units the serial budget checks.
struct MeshCounts {
    uint64_t triangles = 0;
    // Nodes of every non-null face triangulation (the serial vertex budget).
    uint64_t vertices = 0;
    // Faces + edges + vertices visited by the topology pre-check.
    uint64_t topologyItems = 0;
};

// Extraction limits handed to one mesh call. They only bound work and memory;
// the authoritative per-definition budget is applied at commit.
struct MeshCaps {
    uint64_t triangles = 0;
    uint64_t vertices = 0;
    uint64_t topologyItems = 0;
};

inline uint64_t VertexCapForTriangles(uint64_t triangles) {
    return triangles > UINT32_MAX / 3 ? UINT32_MAX : triangles * 3;
}

inline uint64_t TopologyCapForTriangles(uint64_t triangles) {
    return triangles > (UINT64_MAX - 1'024) / 8 ? UINT64_MAX : triangles * 8 + 1'024;
}

// The serial importer's per-definition check for a definition that may still
// use `triangleBudget` triangles per occurrence.
inline void CheckDefinitionBudget(const MeshCounts &counts, uint64_t triangleBudget) {
    if (triangleBudget == 0) {
        throw PreviewLimitExceeded("The assembly exceeded the preview triangle budget.");
    }
    if (counts.topologyItems > TopologyCapForTriangles(triangleBudget)) {
        throw PreviewLimitExceeded("The model exceeded the preview topology budget.");
    }
    if (counts.vertices > VertexCapForTriangles(triangleBudget)
        || counts.triangles > triangleBudget) {
        throw PreviewLimitExceeded("Tessellation exceeded the preview mesh budget.");
    }
}

struct MeshScheduleStatistics {
    unsigned threads = 0;
    size_t groups = 0;
    size_t largestGroup = 0;
    size_t meshed = 0;
    size_t skipped = 0;
};

// Partitions [0, count) into groups that may not be meshed concurrently.
// `owners[i]` lists every shared-state key (for OCCT: TShape addresses of
// faces and edges) definition i writes. Groups come back with ascending
// members, ordered by their first member, so the earliest definitions start
// first and the in-order commit is rarely kept waiting.
template <class Key, class KeyHash = std::hash<Key>>
std::vector<std::vector<size_t>> GroupDefinitionsBySharedKeys(
    const std::vector<std::vector<Key>> &owners) {
    const size_t count = owners.size();
    std::vector<size_t> parent(count);
    for (size_t index = 0; index < count; ++index) parent[index] = index;
    const auto find = [&](size_t index) {
        while (parent[index] != index) {
            parent[index] = parent[parent[index]];
            index = parent[index];
        }
        return index;
    };
    std::unordered_map<Key, size_t, KeyHash> firstOwner;
    for (size_t index = 0; index < count; ++index) {
        for (const Key &key : owners[index]) {
            auto [entry, inserted] = firstOwner.emplace(key, index);
            if (inserted) continue;
            const size_t a = find(entry->second);
            const size_t b = find(index);
            if (a != b) parent[std::max(a, b)] = std::min(a, b);
        }
    }
    std::vector<std::vector<size_t>> groups;
    std::vector<size_t> groupOfRoot(count, SIZE_MAX);
    for (size_t index = 0; index < count; ++index) {
        const size_t root = find(index);
        if (groupOfRoot[root] == SIZE_MAX) {
            groupOfRoot[root] = groups.size();
            groups.emplace_back();
        }
        groups[groupOfRoot[root]].push_back(index);
    }
    return groups;
}

// Meshes every definition and returns the results in index order, or throws
// the error the in-order commit reaches first.
//
// `multiplicity[i]` is how many visible occurrences reference definition i;
// each of its triangles is displayed that many times.
template <class Result>
std::vector<Result> MeshDefinitionsInParallel(
    const std::vector<uint64_t> &multiplicity,
    const std::vector<std::vector<size_t>> &groups,
    uint64_t maximumDisplayedTriangles,
    unsigned threads,
    const std::function<Result(size_t index, const MeshCaps &caps)> &meshOne,
    const std::function<MeshCounts(const Result &)> &countsOf,
    MeshScheduleStatistics *statistics = nullptr) {
    const size_t count = multiplicity.size();
    struct Slot {
        std::optional<Result> result;
        std::exception_ptr error;
    };
    std::vector<Slot> slots(count);

    // Displayed triangles of every definition finished so far, in any order.
    std::atomic<uint64_t> displayed{0};
    // Set once the attempt is known to fail: nothing new starts after it.
    std::atomic<bool> abandoned{false};
    // Lowest index that failed outright; later definitions cannot matter.
    std::atomic<size_t> firstFailure{SIZE_MAX};
    std::atomic<size_t> meshedCount{0};

    const auto abandon = [&]() { abandoned.store(true, std::memory_order_release); };
    const auto recordFailure = [&](size_t index) {
        size_t current = firstFailure.load(std::memory_order_acquire);
        while (index < current
               && !firstFailure.compare_exchange_weak(current, index,
                                                      std::memory_order_acq_rel)) {
        }
    };

    // Returns false when the rest of the group should not run.
    const auto meshDefinition = [&](size_t index) -> bool {
        if (abandoned.load(std::memory_order_acquire)
            || index > firstFailure.load(std::memory_order_acquire)) {
            return false;
        }
        const uint64_t occurrences = std::max<uint64_t>(1, multiplicity[index]);
        // The serial budget for this definition is (max - earlier) / occurrences,
        // where "earlier" is only known at commit. It is never larger than
        // max / occurrences, so a failure against that loose cap is one the
        // serial importer would also have hit.
        const uint64_t looseTriangles = maximumDisplayedTriangles / occurrences;
        if (looseTriangles == 0) {
            try {
                CheckDefinitionBudget({}, 0);
            } catch (...) {
                slots[index].error = std::current_exception();
            }
            abandon();
            return false;
        }
        // Everything already finished is displayed too, in whatever order, so
        // the whole model cannot fit unless this definition fits in what is
        // left. Capping extraction there bounds peak memory without changing
        // the outcome: if this cap is hit, the total exceeds the budget.
        const uint64_t used = displayed.load(std::memory_order_acquire);
        if (used >= maximumDisplayedTriangles) {
            abandon();
            return false;
        }
        const uint64_t tightTriangles = (maximumDisplayedTriangles - used) / occurrences;
        if (tightTriangles == 0) {
            abandon();
            return false;
        }
        const MeshCaps caps{tightTriangles,
                            VertexCapForTriangles(looseTriangles),
                            TopologyCapForTriangles(looseTriangles)};
        try {
            Result result = meshOne(index, caps);
            const uint64_t triangles = countsOf(result).triangles;
            // triangles <= tightTriangles, so this cannot overflow.
            const uint64_t added = triangles * occurrences;
            const uint64_t total =
                displayed.fetch_add(added, std::memory_order_acq_rel) + added;
            slots[index].result.emplace(std::move(result));
            meshedCount.fetch_add(1, std::memory_order_relaxed);
            if (total > maximumDisplayedTriangles) abandon();
            return true;
        } catch (const PreviewLimitExceeded &) {
            slots[index].error = std::current_exception();
            abandon();
        } catch (...) {
            slots[index].error = std::current_exception();
            recordFailure(index);
        }
        return false;
    };

    size_t largestGroup = 0;
    for (const auto &group : groups) largestGroup = std::max(largestGroup, group.size());
    const unsigned workerCount = static_cast<unsigned>(
        std::max<size_t>(1, std::min<size_t>(threads, groups.size())));
    ParallelForEachIndex(groups.size(), workerCount, [&](size_t groupIndex) {
        for (size_t index : groups[groupIndex]) {
            if (!meshDefinition(index)) break;
        }
    });

    if (statistics) {
        statistics->threads = workerCount;
        statistics->groups = groups.size();
        statistics->largestGroup = largestGroup;
        statistics->meshed = meshedCount.load();
        statistics->skipped = count - statistics->meshed;
    }

    // In-order commit: exactly the checks the serial loop made, against the
    // exact running total of the definitions before each one.
    std::vector<Result> results;
    results.reserve(count);
    uint64_t committed = 0;
    for (size_t index = 0; index < count; ++index) {
        Slot &slot = slots[index];
        if (slot.error) std::rethrow_exception(slot.error);
        if (!slot.result) {
            // Only reachable after the attempt was abandoned because the
            // finished definitions already exceed the displayed budget.
            throw PreviewLimitExceeded("The assembly exceeded the displayed triangle budget.");
        }
        const uint64_t occurrences = std::max<uint64_t>(1, multiplicity[index]);
        const MeshCounts counts = countsOf(*slot.result);
        CheckDefinitionBudget(counts, (maximumDisplayedTriangles - committed) / occurrences);
        committed += counts.triangles * occurrences;
        results.push_back(std::move(*slot.result));
        slot.result.reset();
    }
    return results;
}

} // namespace stepviewer::mesh
