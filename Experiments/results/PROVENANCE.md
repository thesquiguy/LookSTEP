# Benchmark result provenance

`raspberry-pi-occt-vs-solidcore.png` is a flat-shaded software render made by
`Experiments/compare_meshes.py` of the two preview meshes (left: OpenCascade,
right: solidcore) of `electrical/pcb/control_board/3d_models/Raspberry_pi_3_standoffs.step`
from NASA JPL's Open Source Rover (github.com/nasa-jpl/open-source-rover at `725d5b7`,
Apache License 2.0, Copyright 2018 California Institute of Technology). The STEP file
itself is not committed.

| File | SHA-256 |
| --- | --- |
| `raspberry-pi-occt-vs-solidcore.png` | `482e469d61acd97253afe35e35dfd687a307cb2711b0a030853ccebc50e23164` |

`linux-results.jsonl` and `linux-summary.md` hold timings and counts only. The corpus
they were measured on is listed in `Experiments/README.md`; no CAD file is committed.
