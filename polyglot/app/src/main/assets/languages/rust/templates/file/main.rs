fn greet(name: &str) -> String {
    format!("Hello from {name}!")
}

fn main() {
    println!("{}", greet("Rust"));
}
