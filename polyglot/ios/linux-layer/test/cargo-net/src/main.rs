fn main() {
    let mut buf = itoa::Buffer::new();
    println!("cargo-net: itoa from crates.io says {}", buf.format(4096u32 * 12));
}
