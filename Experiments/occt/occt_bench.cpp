// Command-line driver for the generated OCCT importer: one JSON line per file, same fields as
// Experiments/solidcore/lookstep_bench.rs. usage: occt_bench FILE [--tier small|medium|large]
#include "shim.hxx"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <sys/resource.h>

NSMutableData *ImportFile(const char *, NSUInteger, double, double, double, NSUInteger, Metrics *, NSError *);

static double PeakRSSMB() {
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
#ifdef __APPLE__
    return usage.ru_maxrss / 1048576.0;  // bytes
#else
    return usage.ru_maxrss / 1024.0;     // kB
#endif
}

static std::string Json(const std::string &s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        if (static_cast<unsigned char>(c) < 0x20) { out += ' '; continue; }
        out += c;
    }
    return out + "\"";
}

// Writes the archive's displayed triangles (every occurrence placed) as binary STL, for the
// mesh comparison script. Archive v4 layout: see StepMeshImporter.mm's serializer.
static void WriteSTL(const NSMutableData &a, const char *out) {
    size_t at = 0;
    auto u32 = [&] { uint32_t v; std::memcpy(&v, a.data() + at, 4); at += 4; return v; };
    auto f32 = [&] { float v; std::memcpy(&v, a.data() + at, 4); at += 4; return v; };
    auto str = [&] { const uint32_t n = u32(); at += n; };
    at = 4;
    u32(); u32();
    const uint32_t defs = u32(), occs = u32();
    for (int i = 0; i < 5; ++i) u32();  // nodes, displayed, faces, missing, colour encoding
    at += 6 * 4 + 3 * 8;
    struct Def { std::vector<float> p; std::vector<uint32_t> idx; };
    std::vector<Def> d(defs);
    for (auto &def : d) {
        str(); str();
        const uint32_t np = u32(), ni = u32(), ng = u32();
        at += 6 * 4;
        def.p.resize(np * 3);
        std::memcpy(def.p.data(), a.data() + at, np * 12); at += np * 12;
        at += np * 12;  // normals
        def.idx.resize(ni);
        std::memcpy(def.idx.data(), a.data() + at, ni * 4); at += ni * 4;
        at += ng * 28;
    }
    FILE *f = std::fopen(out, "wb");
    char header[80] = "occt";
    std::fwrite(header, 1, 80, f);
    uint32_t count = 0;
    std::fwrite(&count, 4, 1, f);
    for (uint32_t o = 0; o < occs; ++o) {
        u32();
        const uint32_t def = u32();
        u32();
        float m[12];
        for (float &v : m) v = f32();
        at += 16;
        const Def &D = d[def];
        for (size_t t = 0; t + 2 < D.idx.size(); t += 3) {
            float tri[12] = {0, 0, 0};
            for (int k = 0; k < 3; ++k) {
                const float *p = &D.p[D.idx[t + k] * 3];
                for (int r = 0; r < 3; ++r) tri[3 + k * 3 + r] = m[r * 4] * p[0] + m[r * 4 + 1] * p[1] + m[r * 4 + 2] * p[2] + m[r * 4 + 3];
            }
            std::fwrite(tri, 4, 12, f);
            const uint16_t attr = 0;
            std::fwrite(&attr, 2, 1, f);
            ++count;
        }
    }
    std::fseek(f, 80, SEEK_SET);
    std::fwrite(&count, 4, 1, f);
    std::fclose(f);
}

int main(int argc, char **argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: occt_bench FILE [--tier small|medium|large]\n"); return 2; }
    std::string tier = "small";
    for (int i = 2; i + 1 < argc; ++i) if (!std::strcmp(argv[i], "--tier")) tier = argv[i + 1];
    // LookSTEP's StepPreviewImportBudget tiers.
    double rel = 0.0008, mn = 0.02, mx = 0.2;
    if (tier == "medium") { rel = 0.0012; mn = 0.03; mx = 0.3; }
    if (tier == "large") { rel = 0.0032; mn = 0.08; mx = 0.8; }
    std::string name = argv[1];
    if (auto slash = name.rfind('/'); slash != std::string::npos) name = name.substr(slash + 1);
    std::ifstream f(argv[1], std::ios::binary | std::ios::ate);
    const long long bytes = f ? static_cast<long long>(f.tellg()) : -1;
    Metrics metrics;
    NSError error;
    NSMutableData *archive = ImportFile(argv[1], std::getenv("MAX_TRIS") ? std::strtoul(std::getenv("MAX_TRIS"), nullptr, 10) : 750'000, rel, mn, mx, 0, &metrics, &error);
    std::printf("{\"engine\":\"occt\",\"file\":%s,\"bytes\":%lld,\"tier\":%s,\"ok\":%s", Json(name).c_str(), bytes,
                Json(tier).c_str(), archive ? "true" : "false");
    if (archive) {
        for (const auto &[key, value] : metrics) std::printf(",\"%s\":%.6g", key.c_str(), value);
    } else {
        std::printf(",\"error_code\":%ld,\"error\":%s", error.code, Json(error.description + " " + error.detail).c_str());
    }
    std::printf(",\"peak_rss_mb\":%.1f}\n", PeakRSSMB());
    if (archive && std::getenv("MESH_OUT")) WriteSTL(*archive, std::getenv("MESH_OUT"));
    delete archive;
    return archive ? 0 : 1;
}
