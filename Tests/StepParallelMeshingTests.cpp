// Scheduling and budget tests for StepParallelMeshing.hxx. OCCT-free: the mesh
// function is simulated, and every parallel outcome is compared against a
// direct transcription of the serial importer's per-definition loop.

#include "../Sources/StepImportCore/StepParallelMeshing.hxx"

#include <atomic>
#include <chrono>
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

// What Tessellate does with its caps: topology first, then the mesh budget.
FakeMesh FakeTessellate(size_t index, const FakeDefinition &definition, const MeshCaps &caps) {
    if (definition.counts.topologyItems > caps.topologyItems) {
        throw PreviewLimitExceeded("The model exceeded the preview topology budget.");
    }
    if (definition.fatal) throw std::runtime_error("A part has no finite bounds.");
    if (definition.counts.vertices > caps.vertices || definition.counts.triangles > caps.triangles) {
        throw PreviewLimitExceeded("Tessellation exceeded the preview mesh budget.");
    }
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
            FakeMesh mesh = FakeTessellate(index, definitions[index], caps);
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
                   bool jitter) {
    std::vector<uint64_t> multiplicity;
    for (const auto &definition : definitions) multiplicity.push_back(definition.multiplicity);
    RunResult run;
    try {
        run.meshes = MeshDefinitionsInParallel<FakeMesh>(
            multiplicity, groups, maximum, threads,
            [&](size_t index, const MeshCaps &caps) {
                if (jitter) std::this_thread::sleep_for(std::chrono::microseconds((index * 7919) % 200));
                return FakeTessellate(index, definitions[index], caps);
            },
            [](const FakeMesh &mesh) { return mesh.counts; });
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
    for (int trial = 0; trial < 3'000; ++trial) {
        const size_t count = 1 + random() % 40;
        const bool anyFatal = trial % 5 == 0;
        std::vector<FakeDefinition> definitions(count);
        for (auto &definition : definitions) {
            definition.counts.triangles = 1 + random() % 5'000;
            definition.counts.vertices = definition.counts.triangles / 2 + random() % (definition.counts.triangles * 3);
            definition.counts.topologyItems = random() % (definition.counts.triangles * 9 + 1'100);
            definition.multiplicity = 1 + (random() % 4 == 0 ? random() % 50 : 0);
            definition.fatal = anyFatal && random() % 15 == 0;
        }
        const uint64_t maximum = 1'000 + random() % 400'000;
        const unsigned threads = 1 + random() % 6;
        const RunResult serial = SerialReference(definitions, maximum);
        const RunResult parallel = Parallel(definitions, Singletons(count), maximum, threads, trial % 10 == 0);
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
    std::printf("reference fuzz: %zu successes, %zu limit failures\n", successes, limits);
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
        [&](size_t index, const MeshCaps &) {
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
            [&](size_t index, const MeshCaps &caps) {
                ++meshed;
                const uint64_t triangles = 600;
                if (triangles > caps.triangles) throw PreviewLimitExceeded("mesh budget");
                return FakeMesh{index, {triangles, triangles, triangles}};
            },
            [](const FakeMesh &mesh) { return mesh.counts; },
            &statistics);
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
            [&](size_t index, const MeshCaps &) {
                if (index == 3) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    throw std::runtime_error("three");
                }
                if (index == 7) throw std::runtime_error("seven");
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
}

void TestThreadCount() {
    Expect(MeshThreadCount(1, 100) == 1, "one core: serial");
    Expect(MeshThreadCount(4, 100) == 3, "M-series base: leaves one P-core free");
    Expect(MeshThreadCount(12, 100) == kMaximumMeshThreads, "large chips are capped");
    Expect(MeshThreadCount(12, 2) == 2, "never more threads than parts");
    Expect(MeshThreadCount(12, 0) == 1, "empty models still get one thread");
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

} // namespace

int main() {
    TestThreadCount();
    TestGrouping();
    TestParallelForEachVisitsEveryIndexOnce();
    TestFatalErrorReportedInOrder();
    TestAbandonsOverflowEarly();
    TestConcurrencyBounds();
    TestMatchesSerialReference();
    if (failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("PASS: parallel meshing scheduler\n");
    return EXIT_SUCCESS;
}
