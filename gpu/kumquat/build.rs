use std::{env, path::PathBuf, process::Command};

fn main() {
    let out = PathBuf::from(env::var_os("OUT_DIR").unwrap());
    let include = "../../app/src/main/cpp/utils";
    let compiler = env::var_os("CXX_aarch64_linux_android").expect("NDK C++ compiler");
    let object = out.join("ahb_port.o");
    let status = Command::new(compiler)
        .args(["-std=c++17", "-fno-exceptions", "-fno-rtti", "-fPIC", "-O2", "-Wall", "-Wextra"])
        .args(["-I", include, "-c", "src/ahb_port.cpp", "-o"])
        .arg(&object)
        .status().expect("compile the AHB service");
    assert!(status.success());
    println!("cargo:rerun-if-changed=src/ahb_port.cpp");
    println!("cargo:rerun-if-changed={include}/completion_port.h");
    println!("cargo:rerun-if-env-changed=CXX_aarch64_linux_android");
    println!("cargo:rustc-link-arg={}", object.display());
    println!("cargo:rustc-link-arg=-lc++_shared");
}
