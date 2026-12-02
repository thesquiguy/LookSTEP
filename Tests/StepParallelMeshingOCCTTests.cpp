// OCCT thread-safety check for per-part parallel meshing.
//
// Builds an assembly-like set of curved parts, including parts that share
// B-rep sub-shapes the way STEP instancing can, then meshes it twice: serially
// in definition order, and through MeshDefinitionsInParallel with shared parts
// grouped. Every triangle must match exactly, at full quality and after a
// coarsening retry. Run it under ThreadSanitizer to catch races in OCCT.

#include "../Sources/StepImportCore/StepParallelMeshing.hxx"

#include <BRepAlgoAPI_Cut.hxx>
#include <BRepFilletAPI_MakeFillet.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCone.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepPrimAPI_MakeSphere.hxx>
#include <BRepPrimAPI_MakeTorus.hxx>
#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <IMeshTools_Parameters.hxx>
#include <Poly_Triangulation.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_TShape.hxx>
#include <gp_Ax2.hxx>
#include <gp_Trsf.hxx>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace stepviewer::mesh;

namespace {

struct Extracted {
    std::vector<double> points;
    std::vector<int> triangles;
    MeshCounts counts;
};

TopoDS_Shape MakePart(int index) {
    const double size = 10.0 + index % 7;
    const gp_Pnt origin(index * 30.0, (index % 5) * 30.0, 0);
    switch (index % 6) {
    case 0: {
        TopoDS_Shape box = BRepPrimAPI_MakeBox(origin, size, size * 0.7, size * 0.5).Shape();
        BRepFilletAPI_MakeFillet fillet(box);
        for (TopExp_Explorer edge(box, TopAbs_EDGE); edge.More(); edge.Next()) {
            fillet.Add(size * 0.08, TopoDS::Edge(edge.Current()));
        }
        return fillet.Shape();
    }
    case 1: return BRepPrimAPI_MakeSphere(origin, size * 0.5).Shape();
    case 2: return BRepPrimAPI_MakeTorus(gp_Ax2(origin, gp::DZ()), size * 0.6, size * 0.15).Shape();
    case 3: return BRepPrimAPI_MakeCone(gp_Ax2(origin, gp::DZ()), size * 0.5, size * 0.1, size).Shape();
    case 4: {
        TopoDS_Shape block = BRepPrimAPI_MakeBox(origin, size, size, size).Shape();
        TopoDS_Shape hole = BRepPrimAPI_MakeCylinder(
            gp_Ax2(origin.Translated(gp_Vec(size / 2, size / 2, -1)), gp::DZ()),
            size * 0.3, size + 2).Shape();
        return BRepAlgoAPI_Cut(block, hole).Shape();
    }
    default: return BRepPrimAPI_MakeCylinder(gp_Ax2(origin, gp::DZ()), size * 0.4, size).Shape();
    }
}

// Definitions in first-occurrence order. Some reuse another definition's
// solid (same TShape, new location) or wrap it in a compound, which is how
// STEP files share geometry between products.
std::vector<TopoDS_Shape> MakeDefinitions(int count) {
    std::vector<TopoDS_Shape> parts;
    for (int index = 0; index < count; ++index) {
        if (index > 0 && index % 11 == 0) {
            gp_Trsf move;
            move.SetTranslation(gp_Vec(0, 0, 50));
            parts.push_back(parts[index - 3].Moved(TopLoc_Location(move)));
        } else if (index > 0 && index % 13 == 0) {
            BRep_Builder builder;
            TopoDS_Compound compound;
            builder.MakeCompound(compound);
            builder.Add(compound, parts[index - 1]);
            builder.Add(compound, MakePart(index));
            parts.push_back(compound);
        } else {
            parts.push_back(MakePart(index));
        }
    }
    return parts;
}

Extracted MeshAndExtract(const TopoDS_Shape &shape, double deflection, double angle) {
    IMeshTools_Parameters parameters;
    parameters.Deflection = deflection;
    parameters.Angle = angle;
    parameters.Relative = Standard_False;
    parameters.AllowQualityDecrease = Standard_True;
    parameters.InParallel = Standard_False;
    BRepMesh_IncrementalMesh mesher(shape, parameters);
    if (!mesher.IsDone()) throw std::runtime_error("mesh failed");
    Extracted result;
    for (TopExp_Explorer explorer(shape, TopAbs_FACE); explorer.More(); explorer.Next()) {
        TopLoc_Location location;
        const Handle(Poly_Triangulation) triangulation =
            BRep_Tool::Triangulation(TopoDS::Face(explorer.Current()), location);
        if (triangulation.IsNull()) continue;
        const int base = static_cast<int>(result.points.size() / 3);
        for (int node = 1; node <= triangulation->NbNodes(); ++node) {
            const gp_Pnt point = triangulation->Node(node).Transformed(location.Transformation());
            result.points.insert(result.points.end(), {point.X(), point.Y(), point.Z()});
        }
        for (int triangle = 1; triangle <= triangulation->NbTriangles(); ++triangle) {
            int a, b, c;
            triangulation->Triangle(triangle).Get(a, b, c);
            result.triangles.insert(result.triangles.end(), {base + a, base + b, base + c});
        }
    }
    result.counts.triangles = result.triangles.size() / 3;
    result.counts.vertices = result.points.size() / 3;
    return result;
}

std::vector<const void *> WrittenShapes(const TopoDS_Shape &shape) {
    std::vector<const void *> keys;
    for (TopAbs_ShapeEnum kind : {TopAbs_FACE, TopAbs_EDGE, TopAbs_VERTEX}) {
        for (TopExp_Explorer explorer(shape, kind); explorer.More(); explorer.Next()) {
            keys.push_back(explorer.Current().TShape().get());
        }
    }
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    return keys;
}

constexpr double kFine[2] = {0.02, 12.0 * M_PI / 180.0};
constexpr double kCoarse[2] = {0.32, 48.0 * M_PI / 180.0};

} // namespace

int main(int argc, char **argv) {
    const int count = argc > 1 ? std::atoi(argv[1]) : 120;
    const unsigned threads = argc > 2 ? static_cast<unsigned>(std::atoi(argv[2])) : 4;

    // Serial reference on its own copy of the geometry.
    const std::vector<TopoDS_Shape> serialShapes = MakeDefinitions(count);
    std::vector<Extracted> serialFine, serialCoarse;
    const auto serialStart = std::chrono::steady_clock::now();
    for (const auto &shape : serialShapes) serialFine.push_back(MeshAndExtract(shape, kFine[0], kFine[1]));
    const double serialSeconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - serialStart).count();
    for (const auto &shape : serialShapes) serialCoarse.push_back(MeshAndExtract(shape, kCoarse[0], kCoarse[1]));

    const std::vector<TopoDS_Shape> shapes = MakeDefinitions(count);
    std::vector<std::vector<const void *>> owners;
    for (const auto &shape : shapes) owners.push_back(WrittenShapes(shape));
    const auto groups = GroupDefinitionsBySharedKeys(owners);
    size_t largest = 0;
    for (const auto &group : groups) largest = std::max(largest, group.size());
    const std::vector<uint64_t> multiplicity(shapes.size(), 1);

    int failures = 0;
    double parallelSeconds = 0;
    for (const auto *tier : {kFine, kCoarse}) {
        const auto start = std::chrono::steady_clock::now();
        const std::vector<Extracted> parallel = MeshDefinitionsInParallel<Extracted>(
            multiplicity, groups, UINT32_MAX, threads,
            [&](size_t index, const MeshCaps &, ExtractionReservation &reservation) {
                Extracted mesh = MeshAndExtract(shapes[index], tier[0], tier[1]);
                reservation.Reserve(mesh.counts.triangles, mesh.counts.vertices);
                return mesh;
            },
            [](const Extracted &mesh) { return mesh.counts; });
        if (tier == kFine) {
            parallelSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        }
        const auto &reference = tier == kFine ? serialFine : serialCoarse;
        for (size_t index = 0; index < reference.size(); ++index) {
            if (parallel[index].points != reference[index].points
                || parallel[index].triangles != reference[index].triangles) {
                ++failures;
                std::fprintf(stderr, "FAIL: definition %zu differs from the serial mesh (%s tier)\n",
                             index, tier == kFine ? "fine" : "coarse");
            }
        }
    }
    if (groups.size() == shapes.size()) {
        ++failures;
        std::fprintf(stderr, "FAIL: the fixture should contain definitions that share shapes\n");
    }
    std::printf("%d definitions, %zu groups (largest %zu), %u threads: serial %.3fs, parallel %.3fs\n",
                count, groups.size(), largest, threads, serialSeconds, parallelSeconds);
    if (failures != 0) return EXIT_FAILURE;
    std::printf("PASS: parallel OCCT meshing matches serial meshing\n");
    return EXIT_SUCCESS;
}
