// Foundation stand-ins so the generated copy of StepMeshImporter.mm builds as plain C++.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

using NSUInteger = unsigned long;
using NSInteger = long;
using NSMutableData = std::vector<uint8_t>;
#define nil nullptr

struct NSError {
    long code = 0;
    std::string description;
    std::string detail;
};

struct NSPath {
    const char *fileSystemRepresentation;
};

using Metrics = std::vector<std::pair<std::string, double>>;
template <typename T> double Num(T value) { return static_cast<double>(value); }

inline void AppendBytes(NSMutableData *data, const void *bytes, size_t length) {
    const auto *p = static_cast<const uint8_t *>(bytes);
    data->insert(data->end(), p, p + length);
}

// Apple Silicon and x86-64 are little-endian.
inline uint32_t CFSwapInt32HostToLittle(uint32_t v) { return v; }
inline uint64_t CFSwapInt64HostToLittle(uint64_t v) { return v; }
