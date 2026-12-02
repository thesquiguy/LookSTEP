#pragma once

#include <pthread.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#include <pthread/qos.h>
#include <sys/sysctl.h>
#else
#include <cstdio>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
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
// Two separate memory controls:
// - Extraction (the importer's own vertex/index buffers) draws on one shared
//   ExtractionBudget. A worker reserves its exact triangle and vertex counts
//   before it allocates, so concurrent workers can never all claim the same
//   remaining budget.
// - OCCT's in-flight meshing memory is allocated inside BRepMesh before any
//   counts are known, so it cannot be reserved up front. It is tracked by
//   measured resident memory instead: above the admission limit only one part
//   is meshed at a time, which is exactly the serial importer's peak.
//
// Contract with the caller:
// - Definitions are indexed in first-occurrence order, which is the order the
//   serial importer meshed them in.
// - Definitions that share any OCCT sub-shape (face, edge, or vertex TShape)
//   must be in the same group. A group is meshed serially, in index order, by
//   one worker, so no two threads ever write triangulation onto the same shape.
// - The mesh function must not touch shared OCAF/XCAF document state. Names,
//   shapes, colors, and topology counts are resolved on the calling thread.
// - The mesh function calls ExtractionReservation::Reserve once, with its
//   final counts, before allocating output buffers.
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

// Thrown by ExtractionReservation::Reserve when the shared triangle budget
// cannot hold this definition. That proves the model does not fit, so the
// attempt stops; the in-order commit then reports the serial importer's error.
class ExtractionBudgetExhausted final : public std::exception {
public:
    const char *what() const noexcept override { return "extraction budget exhausted"; }
};

// Thrown by ExtractionReservation::Reserve when the shared vertex pool is
// exhausted. Unlike a triangle overflow that does not prove the model cannot
// fit, so the definition is extracted again, serially, at commit.
class DeferredExtraction final : public std::exception {
public:
    const char *what() const noexcept override { return "extraction deferred to commit"; }
};

// Each worker holds one in-flight OCCT mesher working set; the cap keeps the
// worst case a small, fixed multiple of the serial importer's.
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
inline unsigned MeshThreadCount(unsigned performanceCores, size_t definitionCount) {
    const unsigned spare = performanceCores > 1 ? performanceCores - 1 : 1u;
    const size_t useful = std::max<size_t>(1, definitionCount);
    return static_cast<unsigned>(
        std::clamp<size_t>(std::min<size_t>(spare, useful), 1, kMaximumMeshThreads));
}

// The same resident-size measure the import service's watchdog enforces.
inline uint64_t CurrentResidentBytes() {
#if defined(__APPLE__)
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) {
        return 0;
    }
    return info.resident_size;
#else
    unsigned long long pages = 0, resident = 0;
    FILE *file = std::fopen("/proc/self/statm", "r");
    if (!file) return 0;
    const int read = std::fscanf(file, "%llu %llu", &pages, &resident);
    std::fclose(file);
    return read == 2 ? resident * static_cast<uint64_t>(sysconf(_SC_PAGESIZE)) : 0;
#endif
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

// Per-definition limits handed to one mesh call. Failing one of these is
// authoritative: the serial importer's limit for the same definition is never
// larger. The shared, cross-worker limit is the ExtractionReservation.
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

// The largest per-definition caps the serial importer could ever apply to a
// definition with `occurrences` visible occurrences.
inline MeshCaps LooseCaps(uint64_t maximumDisplayedTriangles, uint64_t occurrences) {
    const uint64_t triangles = maximumDisplayedTriangles / std::max<uint64_t>(1, occurrences);
    return {triangles, VertexCapForTriangles(triangles), TopologyCapForTriangles(triangles)};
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

// One extraction budget shared by every worker of one mesh attempt.
//
// Triangles are reserved as displayed triangles (count x occurrences) against
// the model's displayed-triangle limit. Reservations are only made with final
// counts and are only returned if extraction then fails, so a refused
// triangle reservation proves the whole model exceeds the limit.
//
// Vertices are reserved against 3 x the displayed limit. A valid model stays
// within that (each triangulation's nodes are used by its triangles, and each
// stored triangle is displayed at least once), but a triangulation with unused
// nodes could exceed it, so a refused vertex reservation only defers that
// definition to the serial commit rather than failing the attempt.
class ExtractionBudget {
public:
    explicit ExtractionBudget(uint64_t maximumDisplayedTriangles)
        : maximumTriangles_(maximumDisplayedTriangles),
          maximumVertices_(maximumDisplayedTriangles > UINT64_MAX / 3
                               ? UINT64_MAX : maximumDisplayedTriangles * 3) {}

    enum class Grant { granted, triangleOverflow, vertexOverflow };

    Grant TryReserve(uint64_t displayedTriangles, uint64_t vertices) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (displayedTriangles > maximumTriangles_ - triangles_) return Grant::triangleOverflow;
        if (vertices > maximumVertices_ - vertices_) return Grant::vertexOverflow;
        triangles_ += displayedTriangles;
        vertices_ += vertices;
        return Grant::granted;
    }

    void Release(uint64_t displayedTriangles, uint64_t vertices) {
        std::lock_guard<std::mutex> lock(mutex_);
        triangles_ -= displayedTriangles;
        vertices_ -= vertices;
    }

    // True once no further definition (at least one triangle) can fit.
    bool Exhausted() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return triangles_ >= maximumTriangles_;
    }

    uint64_t ReservedTriangles() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return triangles_;
    }

    uint64_t ReservedVertices() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return vertices_;
    }

private:
    mutable std::mutex mutex_;
    const uint64_t maximumTriangles_;
    const uint64_t maximumVertices_;
    uint64_t triangles_ = 0;
    uint64_t vertices_ = 0;
};

// One definition's claim on the shared budget. The mesh function calls
// Reserve once it knows its counts and before allocating output buffers.
class ExtractionReservation {
public:
    // `budget == nullptr` grants unconditionally (the serial commit path,
    // where the exact per-definition caps already bound the extraction).
    ExtractionReservation(ExtractionBudget *budget, uint64_t occurrences)
        : budget_(budget), occurrences_(std::max<uint64_t>(1, occurrences)) {}

    ExtractionReservation(const ExtractionReservation &) = delete;
    ExtractionReservation &operator=(const ExtractionReservation &) = delete;

    void Reserve(uint64_t triangles, uint64_t vertices) {
        if (reserved_) throw std::logic_error("An extraction was reserved twice.");
        if (!budget_) {
            reserved_ = true;
            return;
        }
        // The caller already applied the per-definition cap, which is at most
        // limit / occurrences, so this product cannot overflow.
        const uint64_t displayed = triangles * occurrences_;
        switch (budget_->TryReserve(displayed, vertices)) {
        case ExtractionBudget::Grant::granted:
            reserved_ = true;
            triangles_ = displayed;
            vertices_ = vertices;
            return;
        case ExtractionBudget::Grant::triangleOverflow:
            throw ExtractionBudgetExhausted();
        case ExtractionBudget::Grant::vertexOverflow:
            throw DeferredExtraction();
        }
    }

    bool Reserved() const { return reserved_; }

    // Returns the claim when extraction fails after reserving.
    void Cancel() {
        if (budget_ && reserved_) budget_->Release(triangles_, vertices_);
        reserved_ = false;
        triangles_ = 0;
        vertices_ = 0;
    }

private:
    ExtractionBudget *budget_;
    uint64_t occurrences_;
    bool reserved_ = false;
    uint64_t triangles_ = 0;
    uint64_t vertices_ = 0;
};

// How OCCT's in-flight meshing memory is bounded.
struct MeshMemoryOptions {
    // While resident memory is above this, a new part starts meshing only
    // when no other part is being meshed. 0 disables the gate.
    uint64_t admissionLimitBytes = 0;
    // Resident-size probe; defaults to CurrentResidentBytes.
    std::function<uint64_t()> residentBytes;
};

struct MeshScheduleStatistics {
    unsigned threads = 0;
    size_t groups = 0;
    size_t largestGroup = 0;
    size_t meshed = 0;
    size_t skipped = 0;
    // Definitions re-extracted serially after the shared vertex pool ran out.
    size_t deferred = 0;
    // Times a worker waited for memory before starting OCCT meshing.
    size_t memoryWaits = 0;
    unsigned peakConcurrentMeshes = 0;
    uint64_t peakReservedTriangles = 0;
};

// Partitions [0, count) into groups that may not be meshed concurrently.
// `owners[i]` lists every shared-state key (for OCCT: TShape addresses of
// faces, edges, and vertices) definition i writes. Groups come back with
// ascending members, ordered by their first member, so the earliest
// definitions start first and the in-order commit is rarely kept waiting.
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

// One group per definition, in order: the serial path, where grouping cannot
// matter because only one worker runs.
inline std::vector<std::vector<size_t>> SerialGroups(size_t count) {
    std::vector<std::vector<size_t>> groups(count);
    for (size_t index = 0; index < count; ++index) groups[index] = {index};
    return groups;
}

template <class Result>
using MeshFunction =
    std::function<Result(size_t index, const MeshCaps &caps, ExtractionReservation &reservation)>;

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
    const MeshFunction<Result> &meshOne,
    const std::function<MeshCounts(const Result &)> &countsOf,
    const MeshMemoryOptions &memory = {},
    MeshScheduleStatistics *statistics = nullptr) {
    const size_t count = multiplicity.size();
    struct Slot {
        std::optional<Result> result;
        std::exception_ptr error;
        bool deferred = false;
    };
    std::vector<Slot> slots(count);

    ExtractionBudget budget(maximumDisplayedTriangles);
    // Set once the attempt is known to fail: nothing new starts after it.
    std::atomic<bool> abandoned{false};
    // Lowest index that failed outright; later definitions cannot matter.
    std::atomic<size_t> firstFailure{SIZE_MAX};
    std::atomic<size_t> meshedCount{0};
    std::atomic<size_t> deferredCount{0};
    std::atomic<uint64_t> peakReserved{0};

    // OCCT in-flight memory gate.
    const std::function<uint64_t()> residentBytes =
        memory.residentBytes ? memory.residentBytes : std::function<uint64_t()>(CurrentResidentBytes);
    std::mutex gateMutex;
    std::condition_variable gateChanged;
    unsigned meshing = 0;
    unsigned peakMeshing = 0;
    size_t memoryWaits = 0;
    const auto enterMesher = [&]() {
        std::unique_lock<std::mutex> lock(gateMutex);
        bool waited = false;
        while (memory.admissionLimitBytes != 0 && meshing > 0
               && !abandoned.load(std::memory_order_acquire)
               && residentBytes() > memory.admissionLimitBytes) {
            waited = true;
            // A finishing mesher notifies; the timeout re-measures in case
            // memory was returned some other way.
            gateChanged.wait_for(lock, std::chrono::milliseconds(20));
        }
        if (waited) ++memoryWaits;
        ++meshing;
        peakMeshing = std::max(peakMeshing, meshing);
    };
    const auto leaveMesher = [&]() {
        {
            std::lock_guard<std::mutex> lock(gateMutex);
            --meshing;
        }
        gateChanged.notify_all();
    };

    const auto abandon = [&]() {
        abandoned.store(true, std::memory_order_release);
        gateChanged.notify_all();
    };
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
        // max / occurrences, so a failure against these caps is one the
        // serial importer would also have hit.
        const MeshCaps caps = LooseCaps(maximumDisplayedTriangles, occurrences);
        if (caps.triangles == 0) {
            try {
                CheckDefinitionBudget({}, 0);
            } catch (...) {
                slots[index].error = std::current_exception();
            }
            abandon();
            return false;
        }
        // Every definition has at least one triangle, so once the reserved
        // total reaches the limit the model cannot fit.
        if (budget.Exhausted()) {
            abandon();
            return false;
        }
        ExtractionReservation reservation(&budget, occurrences);
        enterMesher();
        struct MesherScope {
            const decltype(leaveMesher) &leave;
            ~MesherScope() { leave(); }
        } mesherScope{leaveMesher};
        if (abandoned.load(std::memory_order_acquire)) return false;
        try {
            Result result = meshOne(index, caps, reservation);
            if (!reservation.Reserved()) {
                throw std::logic_error("A definition was extracted without reserving its budget.");
            }
            const uint64_t reserved = budget.ReservedTriangles();
            uint64_t peak = peakReserved.load(std::memory_order_relaxed);
            while (reserved > peak && !peakReserved.compare_exchange_weak(peak, reserved)) {}
            slots[index].result.emplace(std::move(result));
            meshedCount.fetch_add(1, std::memory_order_relaxed);
            return true;
        } catch (const ExtractionBudgetExhausted &) {
            // Proven not to fit; the slot stays empty and the commit reports it.
            reservation.Cancel();
            abandon();
        } catch (const DeferredExtraction &) {
            reservation.Cancel();
            slots[index].deferred = true;
            deferredCount.fetch_add(1, std::memory_order_relaxed);
            return true;
        } catch (const PreviewLimitExceeded &) {
            reservation.Cancel();
            slots[index].error = std::current_exception();
            abandon();
        } catch (...) {
            reservation.Cancel();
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

    // In-order commit: exactly the checks the serial loop made, against the
    // exact running total of the definitions before each one. Deferred
    // definitions are extracted here, on this thread, with the exact serial
    // caps; every worker has finished, so nothing else touches their shapes.
    std::vector<Result> results;
    results.reserve(count);
    uint64_t committed = 0;
    size_t deferredExtracted = 0;
    const auto publishStatistics = [&]() {
        if (!statistics) return;
        statistics->threads = workerCount;
        statistics->groups = groups.size();
        statistics->largestGroup = largestGroup;
        statistics->meshed = meshedCount.load() + deferredExtracted;
        statistics->skipped = count - meshedCount.load() - deferredCount.load();
        statistics->deferred = deferredCount.load();
        statistics->memoryWaits = memoryWaits;
        statistics->peakConcurrentMeshes = peakMeshing;
        statistics->peakReservedTriangles = peakReserved.load();
    };
    try {
        for (size_t index = 0; index < count; ++index) {
            Slot &slot = slots[index];
            if (slot.error) std::rethrow_exception(slot.error);
            const uint64_t occurrences = std::max<uint64_t>(1, multiplicity[index]);
            const uint64_t triangleBudget = (maximumDisplayedTriangles - committed) / occurrences;
            if (slot.deferred) {
                CheckDefinitionBudget({}, triangleBudget);
                const MeshCaps exact{triangleBudget, VertexCapForTriangles(triangleBudget),
                                     TopologyCapForTriangles(triangleBudget)};
                ExtractionReservation unconditional(nullptr, occurrences);
                slot.result.emplace(meshOne(index, exact, unconditional));
                ++deferredExtracted;
            }
            if (!slot.result) {
                // Only reachable after the attempt was abandoned because the
                // reserved definitions already exceed the displayed budget.
                // The serial loop would have stopped at or before this
                // definition on its triangle budget, so report its error.
                CheckDefinitionBudget({}, triangleBudget);
                throw PreviewLimitExceeded("Tessellation exceeded the preview mesh budget.");
            }
            const MeshCounts counts = countsOf(*slot.result);
            CheckDefinitionBudget(counts, triangleBudget);
            committed += counts.triangles * occurrences;
            results.push_back(std::move(*slot.result));
            slot.result.reset();
        }
    } catch (...) {
        publishStatistics();
        throw;
    }
    publishStatistics();
    return results;
}

} // namespace stepviewer::mesh
