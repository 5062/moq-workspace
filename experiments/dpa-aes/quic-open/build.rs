//! Compiles engine.c, the engine mode's DOCA shim, where DOCA's headers are: on the card.
fn main() {
    println!("cargo:rustc-check-cfg=cfg(quic_open_doca)");
    println!("cargo:rerun-if-env-changed=QUIC_OPEN_DOCA_DIR");
    println!("cargo:rerun-if-changed=engine.c");
    let doca = std::env::var("QUIC_OPEN_DOCA_DIR").unwrap_or_else(|_| "/opt/mellanox/doca".into());
    if !std::path::Path::new(&format!("{doca}/include/doca_aes_gcm.h")).exists() {
        return;
    }
    println!("cargo:rustc-cfg=quic_open_doca");
    cc::Build::new()
        .file("engine.c")
        .include(format!("{doca}/include"))
        .define("ALLOW_EXPERIMENTAL_API", None)
        .flag_if_supported("-Wno-deprecated-declarations")
        .compile("quic_open_engine");
    println!("cargo:rustc-link-lib=dl");
    println!("cargo:rustc-env=QUIC_OPEN_DOCA_LIB_DIR={doca}/lib/aarch64-linux-gnu");
}
