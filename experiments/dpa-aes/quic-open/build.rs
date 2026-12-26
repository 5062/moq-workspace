//! Compiles engine mode's ways to the engine where DOCA's headers are, on the card: engine.c,
//! and dpdk.c too if `pkg-config` finds DPDK.
use std::process::Command;

fn main() {
    println!("cargo:rustc-check-cfg=cfg(quic_open_doca)");
    println!("cargo:rustc-check-cfg=cfg(quic_open_dpdk)");
    println!("cargo:rerun-if-env-changed=QUIC_OPEN_DOCA_DIR");
    println!("cargo:rerun-if-env-changed=PKG_CONFIG_PATH");
    for file in ["engine.c", "engine.h", "dpdk.c"] {
        println!("cargo:rerun-if-changed={file}");
    }
    let doca = std::env::var("QUIC_OPEN_DOCA_DIR").unwrap_or_else(|_| "/opt/mellanox/doca".into());
    if !std::path::Path::new(&format!("{doca}/include/doca_aes_gcm.h")).exists() {
        return;
    }
    println!("cargo:rustc-cfg=quic_open_doca");
    cc::Build::new()
        .file("engine.c")
        .include(format!("{doca}/include"))
        .define("ALLOW_EXPERIMENTAL_API", None)
        .define("DOCA_LIB_DIR", format!("\"{doca}/lib/aarch64-linux-gnu\"").as_str())
        .flag_if_supported("-Wno-deprecated-declarations")
        .compile("quic_open_engine");
    println!("cargo:rustc-link-lib=dl");

    let flags = |arg| {
        let out = Command::new("pkg-config").args([arg, "libdpdk"]).output().ok().filter(|out| out.status.success())?;
        Some(String::from_utf8(out.stdout).unwrap().split_whitespace().map(str::to_owned).collect::<Vec<_>>())
    };
    let (Some(cflags), Some(libs)) = (flags("--cflags"), flags("--libs-only-L")) else { return };
    println!("cargo:rustc-cfg=quic_open_dpdk");
    let mut build = cc::Build::new();
    build.file("dpdk.c").warnings(false);
    for flag in cflags {
        build.flag(&flag);
    }
    build.compile("quic_open_dpdk");
    // The mlx5 driver loads at runtime from DPDK's plugin directory
    libs.iter().filter_map(|flag| flag.strip_prefix("-L")).for_each(|dir| println!("cargo:rustc-link-search=native={dir}"));
    ["rte_cryptodev", "rte_mbuf", "rte_mempool", "rte_eal"].iter().for_each(|lib| println!("cargo:rustc-link-lib={lib}"));
}
