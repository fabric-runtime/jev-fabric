use std::{env, process::Command};

fn main() {
    println!("cargo:rerun-if-changed=build.rs");
    let output = Command::new(env::var_os("RUSTC").expect("Cargo sets RUSTC"))
        .arg("--version")
        .output()
        .expect("query rustc version");
    assert!(output.status.success());
    let version = String::from_utf8(output.stdout).expect("rustc version is UTF-8");
    let release = version.split_whitespace().nth(1).expect("rustc release");
    println!("cargo:rustc-env=JEV_RUSTC_VERSION={release}");
}
