fn main() {
    println!("cargo:rerun-if-env-changed=KEEL_LIB_DIR");
    if let Ok(dir) = std::env::var("KEEL_LIB_DIR") {
        println!("cargo:rustc-link-search=native={}", dir);
    }
}
