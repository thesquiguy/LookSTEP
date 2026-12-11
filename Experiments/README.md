# Solidcore vs OpenCascade for LookSTEP previews

An experiment, not shipping code. Nothing here is built by the Xcode project.

**Verdict: stay on OpenCascade.** Solidcore reads STEP well and its meshes agree with
OCCT's, but it is slower end to end, uses about twice the memory on the big model, and is a
moving pre-1.0 target. It does not serve LookSTEP's two goals (faster previews on big models,
bigger-model support). Parallel OCCT meshing, already in PR #1, is the bigger speed lever.

## What Solidcore is

[solidcore](https://github.com/tangency-labs/solidcore) (Tangency Labs) is a B-rep solid
modelling kernel in safe Rust, started as a port of NVIDIA's SMLib (from USD BRep) and
developed inside the [SolidCraft](https://github.com/tangency-labs/solidcraft) CAD app.
Apache-2.0. The kernel has a STEP reader (`solidcore-step`) and a mesher (`solidcore-tess`),
but the production STEP import (assembly walk, colours, names, healing, SMLib trims) lives in
SolidCraft's `solidcraft-kernel-solidcore` crate (MIT OR Apache-2.0). That crate is what a
port would link, so the benchmark uses it. Versions measured: SolidCraft `4be7c69a` (0.60.2),
solidcore `189f5d6`, both from 2026-12-11.

## What was compared

- `occt/`: the shipping importer, `Sources/StepImportBridge/StepMeshImporter.mm`, turned
  into a command-line tool. `make_occt_bench.py` copies its OCCT code verbatim and swaps only
  the Foundation glue (NSData, NSError), so it runs the same reader settings, shape-fix set,
  budgets and simplification ladder. OCCT 7.9.3, as in THIRD_PARTY.md.
- `solidcore/lookstep_bench.rs`: the same job on solidcore. `step_import_unchecked` (the
  import SolidCraft offers "for a caller that only meshes"), then `Body::mesh` of every placed
  body at LookSTEP's tier tolerances: chord = part diagonal x relative deflection, clamped,
  and LookSTEP's 12 degree angle.
- `compare_meshes.py`: surface area, open edges and sampled surface distance between the two
  meshes of a file, plus a side-by-side render.
- `run_bench.py` runs a folder; `summarize.py` makes the table.

Each file ran as OCCT serial (shipping), OCCT with parallel meshing (`OCCT_PARALLEL=1`, what
PR #1 enables), solidcore on all 4 cores (its default), and solidcore pinned to 1 core.
Linux, 4-core Xeon 2.3 GHz, small tier unless noted. One run each, so small-file times are
noisy; the totals and the big files are what matter.

Corpus: 54 real files (NASA JPL Open Source Rover electronics models including a 16.5 MB
Raspberry Pi 3 assembly, Prusa i3 printed parts, Voron 2.4 and Trident parts) plus a 28 MB
synthetic 500-component, 8,500-body circuit board made by SolidCraft's
`step_board_fixture` example. NIST's test models were not reachable from the cloud sandbox.

## Results

Full table: [results/linux-summary.md](results/linux-summary.md).

| | OpenCascade (shipping) | Solidcore |
| --- | --- | --- |
| Files read (of 55) | 53 | 55 |
| Total time, 53 files both read | 39.8 s serial, 26.6 s parallel mesh | 62.6 s on 4 cores, 109.8 s on 1 core |
| 16.5 MB Raspberry Pi assembly | 7.6 s serial, 5.3 s parallel | 4.2 s on 4 cores, 11.9 s on 1 core |
| 28 MB 500-part board | 21.3 s (simplified to fit 750k triangles); 24.7 s at full detail, 2.06M triangles | 37.4 s, 12.0M triangles (no budget ladder); 20.0 s with the angle limit off, 1.4M triangles |
| Peak memory, board | 443 MB | 897 MB |
| Mesh agreement | reference | surface area within 0.05% on 49 of 53 files, within 1.5% on all; surfaces within sampling resolution (about 1% of the diagonal); visually identical ([render](results/raspberry-pi-occt-vs-solidcore.png)) |
| Files with holes in the mesh (open edges) | 5 | 2 |

What the numbers say:

- **Speed.** Solidcore's STEP read (parse plus building exact B-reps with pcurves) is the slow
  part: a median 2.6 times OCCT's read on 4 cores (up to 16 times on small Prusa parts), 3.5
  times on one core, and 11 s on 4 cores vs OCCT's 6.1 s serial on the board. It wins only on
  the Raspberry Pi and RoboClaw assemblies, by using 4 cores against OCCT's 1 (still ahead of
  OCCT's parallel mesh there: 4.2 s vs 5.3 s on the Pi). Everywhere else it is behind, and on
  one core it is about 2.8 times slower overall.
- **Tessellation.** At the same nominal tolerance Solidcore's mesher refines small radii much
  harder (its angle limit applies wherever the sag exceeds chord/1000): 6 times OCCT's
  triangles on the board, 8 to 10 times on two Prusa parts, fewer than OCCT on many others.
  Matching OCCT's density would need retuning, and LookSTEP's triangle-budget ladder would
  need porting. Per triangle, its mesher is fast; the reader is the bottleneck.
- **Coverage.** Solidcore read every file and was a little more complete: OCCT's meshes had
  holes on 5 files (on two Prusa idlers it silently dropped a face, about 1.5% and 0.35% of
  the area, with no missing-face flag), Solidcore's on 2 (13 unmeshed faces on the rover's
  `d24v22fx_headers_standoff.step`, 8 open edges on one Prusa adapter). The two files OCCT
  "failed" are a LookSTEP bug, not an OCCT limit (below).
- **Memory.** Similar on most files, about 2x OCCT on the big board. Bigger-model support
  is limited by memory, so this goes the wrong way. Solidcore's importer also caps an import at
  10,000 bodies, against LookSTEP's 200,000 occurrences.

## Side finding: a LookSTEP bug

`702462001.stp` (Molex connector) and `1726750613.stp` have a few leaf definitions that are
wireframe only (edges, no faces). `Tessellate` throws `PreviewLimitExceeded` when a definition
meshes to zero triangles, so the importer retries three tiers and then reports **"This
assembly is too complex for the current preview limit"** on a 300 KB file that plain OCCT
meshes in 50 ms. Skipping face-less definitions (or treating them as empty, not over-budget)
would fix it. Not changed here.

## Licensing, size, build

| | OpenCascade 7.9.3 | Solidcore via SolidCraft |
| --- | --- | --- |
| Licence | LGPL 2.1 + OCCT exception, dynamic linking required in practice | Apache-2.0 (kernel), MIT OR Apache-2.0 (SolidCraft crates); static link is fine |
| Shipped size | about 45 MB of OCCT, TBB and FreeType libraries (Linux closure of the bench; the Mac bundle is similar) | about 40 MB, one stripped static binary, no runtime deps |
| Build | Homebrew formula, dylib embedding and re-signing script | Rust 1.99.1 (pinned), 101 crates, 9 minutes clean on 4 cores; a C ABI shim and a Cargo build phase in Xcode |
| Stability | mature, 7.x API stable for years | 0.0.x / 0.60.x, API marked experimental, commits daily |

Licensing and packaging are where Solidcore is genuinely better: no LGPL obligations, no
dylib bundling. That is not worth a slower, heavier preview.

## If you ever revisit it

A port is mechanically easy: OCCT is contained in one 860-line file, and a Rust static
library exposing one C function that writes the same `STLK` v4 archive would drop in behind
`StepMeshImporter`. Revisit if solidcore's reader gets several times faster, or if LGPL
compliance becomes a problem.

## Reproducing

Linux (what produced the results):

```sh
# OCCT 7.9.3 from conda-forge
micromamba create -p /tmp/occt -c conda-forge occt=7.9.3 cmake ninja cxx-compiler
cmake -S Experiments/occt -B /tmp/occt-build -G Ninja -DCMAKE_PREFIX_PATH=/tmp/occt
ninja -C /tmp/occt-build

# Solidcore: build the bench as an example of SolidCraft's kernel crate
git clone https://github.com/tangency-labs/solidcraft && cd solidcraft
cp ../LookSTEP/Experiments/solidcore/lookstep_bench.rs crates/kernel-solidcore/examples/
cargo build --release -p solidcraft-kernel-solidcore --example lookstep_bench

pip install numpy scipy pillow
LD_LIBRARY_PATH=/tmp/occt/lib python3 Experiments/run_bench.py STEP_DIR OUT_DIR \
  --occt /tmp/occt-build/occt_bench \
  --solidcore solidcraft/target/release/examples/lookstep_bench --compare
python3 Experiments/summarize.py OUT_DIR/results.jsonl
```

Optional, on a Mac (only if you want Apple Silicon numbers; nothing here needs it): the same
steps work with Homebrew's `opencascade` (`-DCMAKE_PREFIX_PATH=$(brew --prefix opencascade)`)
and rustup. The 1-core run is skipped there (no `taskset`), and solidcore's peak memory reads
0 (it reads `/proc`); use `/usr/bin/time -l` for that.
