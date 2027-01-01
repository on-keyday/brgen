//! Generates one Rust file per .bgn into OUT_DIR: .bgn -> ebmgen -> ebm2rust.
//!
//! BRGEN_TOOL_DIR is the directory with ebmgen and ebm2rust (default: rebrgen/tool of this repository).
use std::path::{Path, PathBuf};
use std::process::Command;

/// (name of the module, .bgn from the root of the repository)
const EXAMPLES: &[(&str, &str)] = &[
    ("pcap", "example/pcap.bgn"),
    ("ether", "example/ether.bgn"),
    ("arp", "example/arp.bgn"),
    ("ip", "example/ip.bgn"),
    ("icmp", "example/icmp.bgn"),
    ("tcp", "example/tcp_segment.bgn"),
    ("udp", "example/udp.bgn"),
    ("gre", "example/gre.bgn"),
    ("vxlan", "example/vxlan.bgn"),
    ("geneve", "example/net/geneve.bgn"),
    ("mpls", "example/mpls.bgn"),
    ("dns", "example/dns.bgn"),
    ("tls", "example/tls_record.bgn"),
    ("http", "example/http.bgn"),
];
/// The formats of this application itself, in bgn/
const OWN: &[&str] = &["pcapng", "link"];

fn run(command: &mut Command) {
    let shown = format!("{command:?}");
    let output = command.output().unwrap_or_else(|e| panic!("cannot run {shown}: {e}\nset BRGEN_TOOL_DIR to the directory with ebmgen and ebm2rust"));
    if !output.status.success() {
        panic!("{shown}\n{}", String::from_utf8_lossy(&output.stderr));
    }
}

fn main() {
    let here = PathBuf::from(std::env::var("CARGO_MANIFEST_DIR").unwrap());
    let out = PathBuf::from(std::env::var("OUT_DIR").unwrap());
    let root = here.join("../../..");
    let tools = std::env::var("BRGEN_TOOL_DIR").map(PathBuf::from).unwrap_or_else(|_| root.join("rebrgen/tool"));
    println!("cargo:rerun-if-env-changed=BRGEN_TOOL_DIR");
    println!("cargo:rerun-if-changed=build.rs");
    for tool in ["ebmgen", "ebm2rust"] {
        println!("cargo:rerun-if-changed={}", tools.join(tool).display());
    }
    let generate = |name: &str, source: &Path| {
        println!("cargo:rerun-if-changed={}", source.display());
        let ebm = out.join(format!("{name}.ebm"));
        run(Command::new(tools.join("ebmgen")).arg("-i").arg(source).arg("-o").arg(&ebm));
        run(Command::new(tools.join("ebm2rust")).arg("--zero-copy").arg("-i").arg(&ebm).arg("-o").arg(out.join(format!("{name}.rs"))));
    };
    for (name, source) in EXAMPLES {
        generate(name, &root.join(source));
    }
    for name in OWN {
        generate(name, &here.join(format!("bgn/{name}.bgn")));
    }
}
