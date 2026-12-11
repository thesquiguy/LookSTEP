#!/usr/bin/env python3
"""Run both preview pipelines over a folder of STEP files and write results.tsv.

usage: run_bench.py CORPUS_DIR OUT_DIR --occt PATH --solidcore PATH [--timeout S] [--compare]
Each file is run as: OCCT serial (shipping), OCCT parallel meshing, solidcore on all cores, and
solidcore pinned to one core (Linux only, via taskset). --compare also dumps both meshes and
runs compare_meshes.py on them.
"""
import argparse, json, os, pathlib, shutil, subprocess, sys

ap = argparse.ArgumentParser()
ap.add_argument("corpus"); ap.add_argument("out")
ap.add_argument("--occt", required=True); ap.add_argument("--solidcore", required=True)
ap.add_argument("--timeout", type=float, default=120); ap.add_argument("--compare", action="store_true")
ap.add_argument("--tier", default="small")
a = ap.parse_args()
out = pathlib.Path(a.out); out.mkdir(parents=True, exist_ok=True)
here = pathlib.Path(__file__).resolve().parent
files = sorted(p for p in pathlib.Path(a.corpus).rglob("*") if p.suffix.lower() in (".step", ".stp"))
pin = ["taskset", "-c", "0"] if shutil.which("taskset") else None


def run(cmd, env=None):
    e = dict(os.environ, **(env or {}))
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=a.timeout, env=e)
    except subprocess.TimeoutExpired:
        return {"ok": False, "error": f"timeout {a.timeout}s"}
    line = r.stdout.strip().splitlines()[-1:] or [""]
    try:
        return json.loads(line[0])
    except json.JSONDecodeError:
        return {"ok": False, "error": f"crash rc={r.returncode} {r.stderr.strip()[-200:]}"}


rows = []
for f in files:
    tier = ["--tier", a.tier]
    row = {"file": f.name, "bytes": f.stat().st_size}
    row["occt"] = run([a.occt, str(f)] + tier)
    row["occt_par"] = run([a.occt, str(f)] + tier, {"OCCT_PARALLEL": "1"})
    row["sc"] = run([a.solidcore, str(f)] + tier)
    if pin:
        row["sc_1core"] = run(pin + [a.solidcore, str(f)] + tier)
    if a.compare and row["occt"].get("ok") and row["sc"].get("ok"):
        so, ss = out / "occt.stl", out / "sc.stl"
        run([a.occt, str(f)] + tier, {"MESH_OUT": str(so)})
        run([a.solidcore, str(f)] + tier, {"MESH_OUT": str(ss)})
        r = subprocess.run([sys.executable, "-I", str(here / "compare_meshes.py"), str(so), str(ss), "--labels", "occt,sc"],
                           capture_output=True, text=True, env=dict(os.environ, SAMPLES="50000"))
        try:
            row["cmp"] = json.loads(r.stdout)
        except json.JSONDecodeError:
            row["cmp"] = {"error": r.stderr[-200:]}
    rows.append(row)
    print(json.dumps(row), flush=True)
(out / "results.jsonl").write_text("".join(json.dumps(r) + "\n" for r in rows))
