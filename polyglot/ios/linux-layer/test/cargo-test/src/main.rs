fn main() {
    let n = util::sum_to(10);
    println!("cargo on lxl: sum = {}, built by {}", n, env!("BUILT_BY"));
}

#[cfg(test)]
mod tests {
    #[test]
    fn sums() { assert_eq!(util::sum_to(4), 10); }
}
