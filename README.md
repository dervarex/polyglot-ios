# polyglot-ios

The iPad version of **Polyglot** (write, build and run code in Debian Linux on the iPad: Rust, Python,
JavaScript, TypeScript, Bash, C, C++, Java) and **lxl**, the Linux system-call layer it runs on, which runs
Debian's own arm64 programs inside one iOS process.

This repository is a copy made for building and testing on GitHub's macOS runners. Development happens in a
private repository; each commit here is a snapshot of its iPad parts, in the same folder layout.

- Start here: [`polyglot/ios/README.md`](polyglot/ios/README.md), then [`polyglot/ios/docs/`](polyglot/ios/docs/).
- Builds (Actions tab, started by hand): `polyglot-ios-app` (unsigned `Polyglot.ipa` + simulator screenshots),
  `polyglot-linux-layer` (lxl's tests on macOS + the `LxlTest.ipa` test app), `polyglot-ios-e2e` (every iPad
  language installed through lxl, its templates built, run and tested).
