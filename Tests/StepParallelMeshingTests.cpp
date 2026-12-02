// Scheduling and budget tests for StepParallelMeshing.hxx. OCCT-free: the mesh
// function is simulated, and every parallel outcome is compared against a
// direct transcription of the serial importer's per-definition loop.

#include "../Sources/StepImportCore/StepParallelMeshing.hxx"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace stepviewer::mesh;

namespace {

int failures = 0;

void Expect(bool condition, const std::string &message) {
    if (!condition) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", message.c_str());
    }
}

struct FakeMesh {
    size_t index = 0;
    MeshCounts counts;
};

struct FakeDefinition {
    MeshCounts counts;
    uint64_t multiplicity = 1;
    bool fatal = false;   // e.g. "A part has no finite bounds."
};

// What Tessellate does with its caps: topology first, then the mesh budget,
// then the shared reservation, then the allocation.
FakeMesh FakeTessellate(size_t index, const FakeDefinition &definition, const MeshCaps &caps,
                        ExtractionReservation &reservation) {
    if (definition.counts.topologyItems > caps.topologyItems) {
        throw PreviewLimitExceeded("The model exceeded the preview topology budget.");
    }
    if (definition.fatal) throw std::runtime_error("A part has no finite bounds.");
    if (definition.counts.vertices > caps.vertices || definition.counts.triangles > caps.triangles) {
        throw PreviewLimitExceeded("Tessellation exceeded the preview mesh budget.");
    }
    reservation.Reserve(definition.counts.triangles, definition.counts.vertices);
    return {index, definition.counts};
}

enum class Outcome { success, limit, fatal };

struct RunResult {
    Outcome outcome = Outcome::success;
    std::vector<FakeMesh> meshes;
};

// The pre-change importer loop, transcribed.
RunResult SerialReference(const std::vector<FakeDefinition> &definitions, uint64_t maximum) {
    RunResult run;
    uint64_t committed = 0;
    try {
        for (size_t index = 0; index < definitions.size(); ++index) {
            const uint64_t budget = (maximum - committed) / definitions[index].multiplicity;
            if (budget == 0) throw PreviewLimitExceeded("triangle budget");
            const MeshCaps caps{budget, VertexCapForTriangles(budget), TopologyCapForTriangles(budget)};
            ExtractionReservation unconditional(nullptr, 1);
            FakeMesh mesh = FakeTessellate(index, definitions[index], caps, unconditional);
            committed += mesh.counts.triangles * definitions[index].multiplicity;
            run.meshes.push_back(mesh);
        }
    } catch (const PreviewLimitExceeded &) {
        run.outcome = Outcome::limit;
        run.meshes.clear();
    } catch (...) {
        run.outcome = Outcome::fatal;
        run.meshes.clear();
    }
    return run;
}

RunResult Parallel(const std::vector<FakeDefinition> &definitions,
                   const std::vector<std::vector<size_t>> &groups,
                   uint64_t maximum,
                   unsigned threads,
                   bool jitter,
                   MeshScheduleStatistics *statistics = nullptr) {
    std::vector<uint64_t> multiplicity;
    for (const auto &definition : definitions) multiplicity.push_back(definition.multiplicity);
    RunResult run;
    try {
        run.meshes = MeshDefinitionsInParallel<FakeMesh>(
            multiplicity, groups, maximum, threads,
            [&](size_t index, const MeshCaps &caps, ExtractionReservation &reservation) {
                if (jitter) std::this_thread::sleep_for(std::chrono::microseconds((index * 7919) % 200));
                return FakeTessellate(index, definitions[index], caps, reservation);
            },
            [](const FakeMesh &mesh) { return mesh.counts; }, {}, statistics);
    } catch (const PreviewLimitExceeded &) {
        run.outcome = Outcome::limit;
    } catch (...) {
        run.outcome = Outcome::fatal;
    }
    return run;
}

std::vector<std::vector<size_t>> Singletons(size_t count) {
    std::vector<std::vector<size_t>> groups;
    for (size_t index = 0; index < count; ++index) groups.push_back({index});
    return groups;
}

void TestMatchesSerialReference() {
    std::mt19937_64 random(20261202);
    size_t successes = 0;
    size_t limits = 0;
    size_t deferred = 0;
    for (int trial = 0; trial < 3'000; ++trial) {
        const size_t count = 1 + random() % 40;
        const uint64_t maximum = 1'000 + random() % 400'000;
        const uint64_t maximumForVertices = maximum * 2;
        const bool anyFatal = trial % 5 == 0;
        std::vector<FakeDefinition> definitions(count);
        for (auto &definition : definitions) {
            definition.counts.triangles = 1 + random() % 5'000;
            definition.counts.vertices = definition.counts.triangles / 2 + random() % (definition.counts.triangles * 3);
            // Some triangulations carry unused nodes, so vertices can outrun
            // triangles; that is what exhausts the shared vertex pool.
            if (random() % 6 == 0) definition.counts.vertices = random() % (maximumForVertices + 1);
            definition.counts.topologyItems = random() % (definition.counts.triangles * 9 + 1'100);
            definition.multiplicity = 1 + (random() % 4 == 0 ? random() % 50 : 0);
            definition.fatal = anyFatal && random() % 15 == 0;
        }
        const unsigned threads = 1 + random() % 6;
        const RunResult serial = SerialReference(definitions, maximum);
        MeshScheduleStatistics statistics;
        const RunResult parallel = Parallel(definitions, Singletons(count), maximum, threads,
                                            trial % 10 == 0, &statistics);
        deferred += statistics.deferred;
        const std::string label = "trial " + std::to_string(trial);

        // A model that fits always succeeds with byte-identical, in-order output.
        Expect((serial.outcome == Outcome::success) == (parallel.outcome == Outcome::success),
               label + ": success must match the serial importer");
        if (serial.outcome == Outcome::success && parallel.outcome == Outcome::success) {
            ++successes;
            Expect(serial.meshes.size() == parallel.meshes.size(), label + ": mesh count");
            for (size_t index = 0; index < serial.meshes.size() && index < parallel.meshes.size(); ++index) {
                Expect(parallel.meshes[index].index == index, label + ": result order");
            }
        }
        // Without fatal parts the failure kind matches too, so retries still happen.
        if (!anyFatal) {
            Expect(serial.outcome == parallel.outcome, label + ": failure kind must match");
            if (serial.outcome == Outcome::limit) ++limits;
        }
    }
    Expect(successes > 300 && limits > 300, "fuzz covered both fitting and overflowing models");
    Expect(deferred > 0, "fuzz exercised deferred extraction");
    std::printf("reference fuzz: %zu successes, %zu limit failures, %zu deferred extractions\n",
                successes, limits, deferred);
}

void TestConcurrencyBounds() {
    const size_t count = 64;
    std::vector<uint64_t> multiplicity(count, 1);
    // Group {0, 5, 9} and {1, 2} share shapes; their members must never overlap.
    std::vector<std::vector<size_t>> groups = {{0, 5, 9}, {1, 2}};
    for (size_t index = 3; index < count; ++index) {
        if (index != 5 && index != 9) groups.push_back({index});
    }
    std::atomic<int> inFlight{0};
    std::atomic<int> peak{0};
    std::atomic<int> groupA{0};
    std::atomic<int> groupB{0};
    std::atomic<bool> overlapped{false};
    std::vector<size_t> orderInA;
    const auto results = MeshDefinitionsInParallel<FakeMesh>(
        multiplicity, groups, 1'000'000, 3,
        [&](size_t index, const MeshCaps &, ExtractionReservation &reservation) {
            const int now = inFlight.fetch_add(1) + 1;
            int previous = peak.load();
            while (now > previous && !peak.compare_exchange_weak(previous, now)) {}
            std::atomic<int> *group = (index == 0 || index == 5 || index == 9) ? &groupA
                : (index == 1 || index == 2) ? &groupB : nullptr;
            if (group && group->fetch_add(1) != 0) overlapped = true;
            if (group == &groupA) orderInA.push_back(index);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            if (group) group->fetch_sub(1);
            inFlight.fetch_sub(1);
            reservation.Reserve(10, 10);
            return FakeMesh{index, {10, 10, 10}};
        },
        [](const FakeMesh &mesh) { return mesh.counts; });
    Expect(peak.load() <= 3, "never more workers than requested");
    Expect(peak.load() >= 2, "work actually ran in parallel");
    Expect(!overlapped.load(), "definitions sharing shapes never mesh concurrently");
    Expect(orderInA == std::vector<size_t>({0, 5, 9}), "a shared group meshes in definition order");
    Expect(results.size() == count, "every definition meshed");
    for (size_t index = 0; index < results.size(); ++index) {
        Expect(results[index].index == index, "results in definition order");
    }
}

void TestAbandonsOverflowEarly() {
    // Each part fills the whole budget, so the second finished part proves the
    // model cannot fit; most of the rest should never be meshed.
    const size_t count = 200;
    std::vector<uint64_t> multiplicity(count, 1);
    std::atomic<int> meshed{0};
    MeshScheduleStatistics statistics;
    bool limited = false;
    try {
        MeshDefinitionsInParallel<FakeMesh>(
            multiplicity, Singletons(count), 1'000, 4,
            [&](size_t index, const MeshCaps &caps, ExtractionReservation &reservation) {
                ++meshed;
                const uint64_t triangles = 600;
                if (triangles > caps.triangles) throw PreviewLimitExceeded("mesh budget");
                reservation.Reserve(triangles, triangles);
                return FakeMesh{index, {triangles, triangles, triangles}};
            },
            [](const FakeMesh &mesh) { return mesh.counts; }, {}, &statistics);
    } catch (const PreviewLimitExceeded &) {
        limited = true;
    }
    Expect(limited, "an overflowing model fails with a retryable limit");
    Expect(meshed.load() < 20, "an overflowing attempt stops early (meshed " + std::to_string(meshed.load()) + ")");
    Expect(statistics.skipped > 150, "skipped work is reported");
}

void TestFatalErrorReportedInOrder() {
    // Index 3 fails fatally and index 7 fails fatally later in time; the
    // in-order commit must report index 3's error.
    const size_t count = 10;
    std::vector<uint64_t> multiplicity(count, 1);
    std::string message;
    try {
        MeshDefinitionsInParallel<FakeMesh>(
            multiplicity, Singletons(count), 1'000'000, 4,
            [&](size_t index, const MeshCaps &, ExtractionReservation &reservation) {
                if (index == 3) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    throw std::runtime_error("three");
                }
                if (index == 7) throw std::runtime_error("seven");
                reservation.Reserve(1, 1);
                return FakeMesh{index, {1, 1, 1}};
            },
            [](const FakeMesh &mesh) { return mesh.counts; });
    } catch (const std::runtime_error &error) {
        message = error.what();
    }
    Expect(message == "three", "the earliest definition's error is reported, got '" + message + "'");
}

void TestGrouping() {
    // 0-3 share via key 1, 3-5 via key 2: one transitive group {0,3,5}.
    const std::vector<std::vector<int>> owners = {{1}, {10}, {11}, {1, 2}, {12}, {2}, {}};
    const auto groups = GroupDefinitionsBySharedKeys(owners);
    const std::vector<std::vector<size_t>> expected = {{0, 3, 5}, {1}, {2}, {4}, {6}};
    Expect(groups == expected, "shared keys group transitively, ordered by first member");
    const std::vector<std::vector<size_t>> serial = {{0}, {1}, {2}};
    Expect(SerialGroups(3) == serial, "the serial path uses one group per definition, in order");
}

void TestThreadCount() {
    Expect(MeshThreadCount(1, 100) == 1, "one core: serial");
    Expect(MeshThreadCount(4, 100) == 3, "M-series base: leaves one P-core free");
    Expect(MeshThreadCount(12, 100) == kMaximumMeshThreads, "large chips are capped");
    Expect(MeshThreadCount(12, 2) == 2, "never more threads than parts");
    Expect(MeshThreadCount(12, 0) == 1, "empty models still get one thread");
    Expect(MeshThreadCount(12, 1) == 1, "a single part takes the serial path");
    Expect(PerformanceCoreCount() >= 1, "core count is positive");
}

void TestParallelForEachVisitsEveryIndexOnce() {
    for (unsigned threads : {1u, 2u, 8u}) {
        std::vector<std::atomic<int>> visits(1'000);
        ParallelForEachIndex(visits.size(), threads, [&](size_t index) { ++visits[index]; });
        bool once = true;
        for (auto &count : visits) once = once && count.load() == 1;
        Expect(once, "every index visited exactly once with " + std::to_string(threads) + " threads");
    }
    ParallelForEachIndex(0, 4, [&](size_t) { Expect(false, "no calls for zero work"); });
}


// Releases all `count` callers at once, so every worker reaches the shared
// budget with its counts known and nothing yet reserved.
class StartingGate {
public:
    explicit StartingGate(int count) : waiting_(count) {}
    void ArriveAndWait() {
        std::unique_lock<std::mutex> lock(mutex_);
        if (--waiting_ == 0) {
            changed_.notify_all();
            return;
        }
        changed_.wait(lock, [&] { return waiting_ == 0; });
    }
private:
    std::mutex mutex_;
    std::condition_variable changed_;
    int waiting_;
};

// Four workers start together, each wanting 60% of the remaining budget.
// Only one may claim it; the rest must be refused before allocating.
void TestFourWorkersCannotClaimTheSameBudget() {
    for (int round = 0; round < 200; ++round) {
        const uint64_t maximum = 10'000;
        std::vector<uint64_t> multiplicity(4, 1);
        StartingGate gate(4);
        std::atomic<int> granted{0};
        std::atomic<int> refused{0};
        std::atomic<int> allocated{0};
        std::atomic<int> peakAllocated{0};
        MeshScheduleStatistics statistics;
        bool limited = false;
        try {
            MeshDefinitionsInParallel<FakeMesh>(
                multiplicity, SerialGroups(4), maximum, 4,
                [&](size_t index, const MeshCaps &caps, ExtractionReservation &reservation) {
                    const MeshCounts counts{6'000, 3'000, 10};
                    if (counts.triangles > caps.triangles) throw PreviewLimitExceeded("cap");
                    gate.ArriveAndWait();
                    try {
                        reservation.Reserve(counts.triangles, counts.vertices);
                    } catch (const ExtractionBudgetExhausted &) {
                        ++refused;
                        throw;
                    }
                    ++granted;
                    const int now = allocated.fetch_add(1) + 1;
                    int peak = peakAllocated.load();
                    while (now > peak && !peakAllocated.compare_exchange_weak(peak, now)) {}
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    return FakeMesh{index, counts};
                },
                [](const FakeMesh &mesh) { return mesh.counts; }, {}, &statistics);
        } catch (const PreviewLimitExceeded &) {
            limited = true;
        }
        const std::string label = "round " + std::to_string(round);
        Expect(granted.load() == 1, label + ": exactly one worker claims the budget (got "
               + std::to_string(granted.load()) + ")");
        Expect(refused.load() == 3, label + ": the other three are refused before allocating");
        Expect(peakAllocated.load() == 1, label + ": only one output buffer was ever allocated");
        Expect(statistics.peakReservedTriangles <= maximum, label + ": reservations never exceed the budget");
        Expect(limited, label + ": the model is reported as not fitting");
        Expect(statistics.peakConcurrentMeshes == 4, label + ": all four workers really ran together");
    }

    // The same start, but four quarters: all four fit and all are granted.
    const uint64_t maximum = 10'000;
    std::vector<uint64_t> multiplicity(4, 1);
    StartingGate gate(4);
    MeshScheduleStatistics statistics;
    const auto results = MeshDefinitionsInParallel<FakeMesh>(
        multiplicity, SerialGroups(4), maximum, 4,
        [&](size_t index, const MeshCaps &, ExtractionReservation &reservation) {
            gate.ArriveAndWait();
            reservation.Reserve(2'500, 2'500);
            return FakeMesh{index, {2'500, 2'500, 10}};
        },
        [](const FakeMesh &mesh) { return mesh.counts; }, {}, &statistics);
    Expect(results.size() == 4, "four quarters of the budget all fit");
    Expect(statistics.peakReservedTriangles == maximum, "the shared budget is filled exactly");
}

// OCCT's mesher memory is gated by measured resident size, separately from
// the extraction budget: over the limit, only one part meshes at a time.
void TestMemoryGateSerializesUnderPressure() {
    for (const bool pressure : {false, true}) {
        const size_t count = 24;
        std::vector<uint64_t> multiplicity(count, 1);
        MeshMemoryOptions memory;
        memory.admissionLimitBytes = 1'000;
        memory.residentBytes = [pressure] { return pressure ? uint64_t{5'000} : uint64_t{10}; };
        MeshScheduleStatistics statistics;
        std::atomic<int> inFlight{0};
        std::atomic<int> peak{0};
        const auto results = MeshDefinitionsInParallel<FakeMesh>(
            multiplicity, SerialGroups(count), 1'000'000, 4,
            [&](size_t index, const MeshCaps &, ExtractionReservation &reservation) {
                const int now = inFlight.fetch_add(1) + 1;
                int previous = peak.load();
                while (now > previous && !peak.compare_exchange_weak(previous, now)) {}
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                inFlight.fetch_sub(1);
                reservation.Reserve(10, 10);
                return FakeMesh{index, {10, 10, 10}};
            },
            [](const FakeMesh &mesh) { return mesh.counts; }, memory, &statistics);
        Expect(results.size() == count, "every part still meshes under memory pressure");
        if (pressure) {
            Expect(peak.load() == 1, "over the admission limit, parts mesh one at a time");
            Expect(statistics.memoryWaits > 0, "memory waits are reported");
        } else {
            Expect(peak.load() > 1, "under the admission limit, parts mesh in parallel");
            Expect(statistics.memoryWaits == 0, "no memory waits without pressure");
        }
    }
}

// Two parts whose vertices together exceed the shared vertex pool (but each
// fits the serial per-part cap) must still import: the second is deferred and
// extracted serially at commit, exactly as the serial importer would.
void TestVertexPoolDefersInsteadOfFailing() {
    std::vector<FakeDefinition> definitions(2);
    for (auto &definition : definitions) definition.counts = {10, 2'000, 10};
    const uint64_t maximum = 1'000;  // vertex pool = 3'000
    MeshScheduleStatistics statistics;
    const RunResult serial = SerialReference(definitions, maximum);
    const RunResult parallel = Parallel(definitions, SerialGroups(2), maximum, 2, false, &statistics);
    Expect(serial.outcome == Outcome::success, "the serial importer accepts this model");
    Expect(parallel.outcome == Outcome::success, "so does the parallel importer");
    Expect(statistics.deferred == 1, "one extraction was deferred to the serial commit");
}

} // namespace

int main() {
    TestThreadCount();
    TestGrouping();
    TestParallelForEachVisitsEveryIndexOnce();
    TestFatalErrorReportedInOrder();
    TestAbandonsOverflowEarly();
    TestConcurrencyBounds();
    TestFourWorkersCannotClaimTheSameBudget();
    TestMemoryGateSerializesUnderPressure();
    TestVertexPoolDefersInsteadOfFailing();
    TestMatchesSerialReference();
    if (failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("PASS: parallel meshing scheduler\n");
    return EXIT_SUCCESS;
}
