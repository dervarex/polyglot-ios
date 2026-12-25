fetch "https://static.rust-lang.org/rustup/dist/$RARCH-unknown-linux-gnu/rustup-init" /tmp/rustup-init
chmod +x /tmp/rustup-init
/tmp/rustup-init -y --no-modify-path --profile minimal --default-toolchain stable \
  -c rust-analyzer -c rustfmt -c clippy -c rust-src
rm -f /tmp/rustup-init
profile rust 'export PATH="$HOME/.cargo/bin:$PATH"'
