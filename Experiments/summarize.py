#!/usr/bin/env python3
"""Summarise run_bench.py's results.jsonl as a Markdown table plus totals."""
import json, sys

rows = [json.loads(l) for l in open(sys.argv[1])]


def t(r, eng):
    x = r.get(eng, {})
    if not x.get("ok"):
        return None
    return x.get("totalSeconds", x.get("total_s"))


def fmt(v):
    return "fail" if v is None else f"{v:.2f}"


print("| File | MB | OCCT serial s | OCCT par s | Solidcore 4c s | Solidcore 1c s | Tris OCCT / SC | Area diff | p99 dist | RSS MB OCCT / SC | Notes |")
print("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|")
tot = {"occt": 0, "occt_par": 0, "sc": 0, "sc_1core": 0}
both = 0
for r in sorted(rows, key=lambda r: -r["bytes"]):
    o, op, s, s1 = (t(r, e) for e in ("occt", "occt_par", "sc", "sc_1core"))
    c = r.get("cmp", {})
    notes = []
    for e in ("occt", "sc"):
        x = r.get(e, {})
        if not x.get("ok"):
            notes.append(f"{e}: {x.get('error', '')[:90]}")
    sc = r.get("sc", {})
    if sc.get("ok") and (sc.get("failed_bodies") or sc.get("unmeshed_faces") or sc.get("refused_bodies")):
        notes.append(f"sc: {sc['failed_bodies']} bodies failed, {sc['unmeshed_faces']} faces unmeshed, {sc['refused_bodies']} refused")
    oc = r.get("occt", {})
    if oc.get("ok") and oc.get("missingFaces"):
        notes.append(f"occt: {int(oc['missingFaces'])} faces missing")
    if oc.get("ok") and oc.get("simplificationLevel"):
        notes.append(f"occt simplified x{int(oc['simplificationLevel'])}")
    area = ""
    if c.get("occt_area"):
        area = f"{100 * (c['sc_area'] - c['occt_area']) / c['occt_area']:+.2f}%"
    p99 = f"{100 * max(c.get('occt_to_sc_p99', 0), c.get('sc_to_occt_p99', 0)):.2f}%" if c.get("diag") else ""
    tris = f"{int(oc['triangles']) if oc.get('ok') else '-'} / {sc['triangles'] if sc.get('ok') else '-'}"
    rss = f"{oc.get('peak_rss_mb', 0):.0f} / {sc.get('peak_rss_mb', 0):.0f}"
    if None not in (o, op, s, s1):
        both += 1
        for k, v in zip(tot, (o, op, s, s1)):
            tot[k] += v
    print(f"| {r['file']} | {r['bytes'] / 1e6:.2f} | {fmt(o)} | {fmt(op)} | {fmt(s)} | {fmt(s1)} | {tris} | {area} | {p99} | {rss} | {'; '.join(notes)} |")
print()
print(f"Files: {len(rows)}. OCCT ok: {sum(1 for r in rows if r['occt'].get('ok'))}. Solidcore ok: {sum(1 for r in rows if r['sc'].get('ok'))}.")
print(f"Total seconds over the {both} files both read: " + ", ".join(f"{k} {v:.1f}" for k, v in tot.items()))
