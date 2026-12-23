// Reassemble the generated ISA table from split parts (each part is kept
// under snapshot-upload size limits; concatenation is byte-identical to
// the single generated_isa.rs produced by tools/gen_isa.py).
use std::fmt::Write as _;
fn main() {
    let out = std::env::var("OUT_DIR").unwrap();
    let mut s = String::new();
    s.push_str("// GENERATED from isa/fm1.yaml by tools/gen_isa.py\n");
    s.push_str("use super::{IsaEntry, SlotKind, SlotSpec};\n");
    s.push_str("pub static ISA: &[IsaEntry] = &[\n");
    for i in 1..=4 {
        let p = format!("src/generated_isa_part{i}.rs");
        println!("cargo:rerun-if-changed={p}");
        s.push_str(&std::fs::read_to_string(&p).unwrap());
    }
    let _ = write!(s, "];\n");
    std::fs::write(format!("{out}/generated_isa.rs"), s).unwrap();
}
