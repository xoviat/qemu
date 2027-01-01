# Chip extension QEMU builds

`.github/workflows/build-qemu.yml` builds patched `qemu-system-arm` binaries
with `--enable-chip-extensions` and the Rust `stm32-demo` extension for Linux
x86_64 and Windows x86_64 (MSYS2 UCRT64). The Windows job enables Git
symbolic links before checkout because QEMU's `libvhost-user` headers use
tracked links; `core.symlinks=false` would turn them into unusable text files.

## Triggers and releases

- A push to `feature/chip-extensions`, a pull request, or a
  `workflow_dispatch` without `release_tag` builds and uploads artifacts only.
- A pushed tag matching `chip-extensions-v*` builds and publishes a GitHub
  release.
- `workflow_dispatch` with a non-empty `release_tag` builds and publishes a
  GitHub release for that tag. The tag is created at the dispatched commit if
  it does not already exist.
- Branch pushes and pull requests never run the release job.

Release assets are created with `gh release create` / `gh release upload`
using `GITHUB_TOKEN` and job-scoped `contents: write` permission.

## Artifacts and packages

The workflow uses `actions/checkout@v4` with `submodules: recursive` and
`actions/upload-artifact@v4` for every build. Package names:

- `qemu-chip-extensions-linux-x86_64.tar.gz`
- `qemu-chip-extensions-windows-x86_64.zip`

Both packages include QEMU's installed `share` runtime data and a `README.md`
with usage commands and the demo library filename:

- Linux: `bin/qemu-system-arm`, `bin/libqemu_stm32_demo_extension.so`,
  `share/qemu/`
- Windows: `qemu-system-arm.exe`, `qemu_stm32_demo_extension.dll`, copied
  non-system MSYS2 UCRT64 DLLs, `share/`

Each build uploads a `.sha256` checksum; the release job adds an aggregate
`SHA256SUMS` file. Linux packages use the system GLib/gmodule and Pixman
libraries. Windows packages bundle the non-system DLLs needed by the executable
and extension.

## Build shape

Both jobs configure with `arm-softmmu`, `--enable-chip-extensions`,
`--disable-docs`, `--disable-werror`, and disable the optional UIs, tools,
tests, and guest agent. The Rust demo is built from
`extensions/rust/Cargo.toml` with `cargo build --release --locked`.

To publish manually, run the workflow on the desired branch with an explicit
`release_tag` such as `chip-extensions-v0.1.0`. Leaving `release_tag` empty
only produces build artifacts. GitHub offers **Run workflow** only after the
workflow exists on the repository's default branch; before then, push a tag to
trigger a release directly:

```sh
git tag chip-extensions-v0.1.0 feature/chip-extensions
git push origin chip-extensions-v0.1.0
```
