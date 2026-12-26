# Avoid repeated generator work

These project-specific settings work with ordinary Openmktr and GNU Make.
Use them explicitly when the project layout and tool versions match. The
default executor still honors phony prerequisites, command changes and the
timestamps on disk. Both examples leave the third-party sources intact.

## U-Boot 2025.01 EFI self-tests

In the `qemu_arm64_defconfig` build, three EFI test applications generate
object files with Kbuild command and header records. The Makefile registers
the final EFI files but omits those objects from the list of records to load.
Consequently, Kbuild sees a missing saved command on each invocation. The
resulting work includes regenerating headers and relinking U-Boot.

[tools/uboot-efi.mk](../tools/uboot-efi.mk) loads the missing records after
`scripts/Makefile.build` in `lib/efi_selftest`. Kbuild still evaluates
`FORCE`, compares the command line and checks the recorded prerequisites.
Unrelated subdirectories and already loaded files are left alone.

From a configured U-Boot output directory, use the following command for
each build. Set `helper` to the absolute path of the supplied file, using
a path without spaces or shell metacharacters. Keep the single quotes
around the Make variable reference.

```sh
helper=/absolute/path/to/Openmktr/tools/uboot-efi.mk
omktr CROSS_COMPILE=aarch64-linux-gnu- HOSTCC=clang-18 \
  'build=-f $(srctree)/scripts/Makefile.build -f '"$helper"' obj' all
```

Use `omktr --ninja` in place of `omktr` for the Ninja workflow. This replaces
the default `build` assignment from U-Boot's `scripts/Kbuild.include`.
Check that assignment before using the helper on another release or a
custom tree. Only use generated Makefiles from a trusted build directory.

## LLVM 19.1.7 TableGen

After a common header changes, CMake may relink `llvm-min-tblgen`.
Its `--write-if-changed` option preserves the timestamps on identical
generated files. The binary can then remain newer than the outputs, so
every subsequent Make invocation runs the generator again.

LLVM supports a separate directory of matching native tools. This is useful
when developing target code with a stable host generator. Use a distinct
host build directory from the same LLVM revision. If you already have the
matching native executable, reuse it.

```sh
src=/absolute/path/to/llvm-project/llvm
host=/absolute/path/to/host-build
target=/absolute/path/to/target-build
native=/absolute/path/to/native-tools
cmake -S "$src" -B "$host" -G "Unix Makefiles" \
  -DCMAKE_MAKE_PROGRAM="$(command -v omktr)" -DCMAKE_BUILD_TYPE=Release
omktr -C "$host" llvm-min-tblgen
mkdir -p "$native"
cp "$host/bin/llvm-min-tblgen" "$native/"
cmake -S "$src" -B "$target" -G "Unix Makefiles" \
  -DCMAKE_MAKE_PROGRAM="$(command -v omktr)" -DCMAKE_BUILD_TYPE=Release \
  -DLLVM_NATIVE_TOOL_DIR="$native"
omktr -C "$target" llvm-config
```

The target build no longer rebuilds the external tool. Rebuild and replace
it when changing LLVM revisions or the host generator's implementation.
Use the in-tree generator if you need automatic host-tool rebuilding.
Replacing the tool or modifying a TableGen input can still trigger repeated
work when the generated content is unchanged. This configuration removes
the unrelated target-header trigger only. Account for the separate host
build when measuring first-use costs.
