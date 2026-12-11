//! LookSTEP preview pipeline on solidcore: read a STEP file and tessellate every placed body
//! at LookSTEP's preview tolerances, printing one JSON line of timings and counts.
//!
//! This is an experiment, not shipping code. It is built as an example of SolidCraft's
//! `solidcraft-kernel-solidcore` crate (see Experiments/solidcore/README.md), because the
//! production STEP importer (assembly walk, colours, names, healing) lives there, not in the
//! bare solidcore kernel.
//!
//! usage: lookstep_bench FILE [--tier small|medium|large] [--checked]
#![allow(clippy::print_stdout, clippy::print_stderr)]

extern crate solidcraft_kernel_solidcore as k;

use std::collections::HashSet;
use std::time::Instant;

/// LookSTEP's StepPreviewImportBudget tiers: (relative, min, max) deflection in model units.
fn tier(name: &str) -> (f64, f64, f64) {
    match name {
        "medium" => (0.0012, 0.03, 0.3),
        "large" => (0.0032, 0.08, 0.8),
        _ => (0.0008, 0.02, 0.2),
    }
}

/// LookSTEP's kAngularDeflection (12 degrees).
const ANGLE: f64 = 12.0 * std::f64::consts::PI / 180.0;

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let Some(path) = args.first() else {
        eprintln!("usage: lookstep_bench FILE [--tier small|medium|large] [--checked]");
        std::process::exit(2);
    };
    let tier_name = args.iter().position(|a| a == "--tier").and_then(|i| args.get(i + 1)).map_or("small", String::as_str);
    let checked = args.iter().any(|a| a == "--checked");
    let (relative, min_defl, max_defl) = tier(tier_name);
    // ANGLE_DEG overrides the facet angle (0: chord only), to study the angle's effect.
    let angle = match std::env::var("ANGLE_DEG").ok().and_then(|s| s.parse::<f64>().ok()) {
        Some(d) if d <= 0.0 => None,
        Some(d) => Some(d.to_radians()),
        None => Some(ANGLE),
    };

    let t0 = Instant::now();
    let bytes = match std::fs::read(path) {
        Ok(b) => b,
        Err(e) => return fail(path, &format!("read: {e}")),
    };
    // STEP is ISO-8859-1 / ASCII with \X\ escapes; a lossy UTF-8 view is what a caller would pass.
    let text = String::from_utf8_lossy(&bytes);
    k::set_step_max_bytes(1 << 30);
    let imported = if checked { k::step_import(&text) } else { k::step_import_unchecked(&text) };
    let import_s = t0.elapsed().as_secs_f64();
    let imp = match imported {
        Ok(i) => i,
        Err(e) => return fail(path, &format!("import: {e}")),
    };

    let t1 = Instant::now();
    let mut triangles: u64 = 0;
    let mut vertices: u64 = 0;
    let mut failed_bodies = 0usize;
    let mut refused_bodies = 0usize;
    let mut unmeshed_faces = 0usize;
    let mut colored = 0usize;
    let mut first_error: Option<String> = None;
    let mut definitions: HashSet<u64> = HashSet::new();
    // MESH_OUT=path writes every placed triangle as binary STL, for the mesh comparison script.
    let mut stl: Option<Vec<u8>> = std::env::var("MESH_OUT").ok().map(|_| vec![0u8; 84]);
    let mut lo = [f64::MAX; 3];
    let mut hi = [f64::MIN; 3];
    for b in &imp.bodies {
        definitions.insert(b.source_item);
        if b.refused.is_some() {
            refused_bodies += 1;
        }
        if b.color.is_some() {
            colored += 1;
        }
        let bx = b.body.outline_bounds();
        let d = [bx.max.x - bx.min.x, bx.max.y - bx.min.y, bx.max.z - bx.min.z];
        let diag = (d[0] * d[0] + d[1] * d[1] + d[2] * d[2]).sqrt();
        let chord = if diag.is_finite() && diag > 0.0 { (diag * relative).clamp(min_defl.max(1e-6), max_defl.max(min_defl)) } else { min_defl };
        match b.body.mesh(&k::MeshTolerance { chord, angle }) {
            Ok(m) => {
                triangles += m.triangles.len() as u64;
                if let Some(out) = stl.as_mut() {
                    for t in &m.triangles {
                        out.extend_from_slice(&[0u8; 12]);
                        for &i in t {
                            let p = m.positions.get(i as usize).copied().unwrap_or_default();
                            for v in [p.x, p.y, p.z] {
                                out.extend_from_slice(&(v as f32).to_le_bytes());
                            }
                        }
                        out.extend_from_slice(&[0u8; 2]);
                    }
                }
                vertices += m.positions.len() as u64;
                for p in &m.positions {
                    for (i, v) in [p.x, p.y, p.z].into_iter().enumerate() {
                        lo[i] = lo[i].min(v);
                        hi[i] = hi[i].max(v);
                    }
                }
            }
            Err(e) => {
                failed_bodies += 1;
                first_error.get_or_insert_with(|| e.to_string());
            }
        }
        unmeshed_faces += b.body.unmeshed_faces();
    }
    let mesh_s = t1.elapsed().as_secs_f64();
    if let (Some(mut out), Ok(path)) = (stl, std::env::var("MESH_OUT")) {
        let n = ((out.len() - 84) / 50) as u32;
        out[80..84].copy_from_slice(&n.to_le_bytes());
        let _ = std::fs::write(path, out);
    }
    let rss = peak_rss_kb();
    let file_name = std::path::Path::new(path).file_name().map_or_else(|| path.clone(), |n| n.to_string_lossy().into_owned());
    println!(
        "{{\"engine\":\"solidcore\",\"file\":{:?},\"bytes\":{},\"tier\":{:?},\"ok\":true,\"import_s\":{:.4},\"mesh_s\":{:.4},\"total_s\":{:.4},\"bodies\":{},\"definitions\":{},\"triangles\":{},\"vertices\":{},\"failed_bodies\":{},\"refused_bodies\":{},\"unmeshed_faces\":{},\"colored_bodies\":{},\"warnings\":{},\"bbox\":[{:.3},{:.3},{:.3},{:.3},{:.3},{:.3}],\"peak_rss_mb\":{:.1},\"first_error\":{:?}}}",
        file_name,
        bytes.len(),
        tier_name,
        import_s,
        mesh_s,
        import_s + mesh_s,
        imp.bodies.len(),
        definitions.len(),
        triangles,
        vertices,
        failed_bodies,
        refused_bodies,
        unmeshed_faces,
        colored,
        imp.warnings.len(),
        lo[0], lo[1], lo[2], hi[0], hi[1], hi[2],
        rss as f64 / 1024.0,
        first_error.unwrap_or_default(),
    );
}

fn fail(path: &str, why: &str) {
    let file_name = std::path::Path::new(path).file_name().map_or_else(|| path.to_string(), |n| n.to_string_lossy().into_owned());
    println!("{{\"engine\":\"solidcore\",\"file\":{file_name:?},\"ok\":false,\"error\":{why:?},\"peak_rss_mb\":{:.1}}}", peak_rss_kb() as f64 / 1024.0);
}

/// Peak resident set (kB) from /proc on Linux; 0 elsewhere (use /usr/bin/time -l on macOS).
fn peak_rss_kb() -> u64 {
    std::fs::read_to_string("/proc/self/status")
        .ok()
        .and_then(|s| s.lines().find(|l| l.starts_with("VmHWM:")).and_then(|l| l.split_whitespace().nth(1)?.parse().ok()))
        .unwrap_or(0)
}
