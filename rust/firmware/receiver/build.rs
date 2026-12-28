fn main() {
    embuild::espidf::sysenv::output();
    // The release workflow stamps these; local builds use the crates' defaults.
    if std::env::var("HIDRTR_FW_VERSION").is_err() {
        if let Ok(version) = std::env::var("HIDRTR_VERSION") {
            println!("cargo:rustc-env=HIDRTR_FW_VERSION={version}");
        }
    }
    for key in ["HIDRTR_FW_VERSION", "HIDRTR_FW_MAJOR", "HIDRTR_FW_MINOR"] {
        println!("cargo:rerun-if-env-changed={key}");
        if let Ok(value) = std::env::var(key) {
            println!("cargo:rustc-env={key}={value}");
        }
    }
}
