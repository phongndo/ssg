# The C++ toolchain for each platform: compilers, clangd, clang-format and
# clang-tidy, plus the environment that points them at the right headers,
# and, apart, a debugger.
#
# macOS uses Xcode's clang and SDK. ssg's platform layer is Objective-C++
# against AppKit and the current macOS SDK, which nixpkgs' Apple SDK trails.
# clangd and clang-tidy come from nixpkgs' LLVM, unwrapped so that nixpkgs'
# headers stay out of the way, and are pointed at Xcode's SDK instead.
#
# Linux uses nixpkgs' LLVM throughout. nixpkgs' clangd and clang-tidy
# wrappers add only libc++ headers, and this compiler uses libstdc++, so
# clangd asks the wrapped compiler for its include directories and
# clang-tidy is given them.
{
  stdenv,
  writeShellScriptBin,
  llvmPackages_22,
}:

let
  llvm = llvmPackages_22;

  # Finds the active Xcode or Command Line Tools, whichever xcode-select names,
  # rather than trusting a DEVELOPER_DIR inherited from another environment.
  xcrun = "/usr/bin/env -u SDKROOT -u DEVELOPER_DIR /usr/bin/xcrun";

  darwin = {
    packages = [
      (writeShellScriptBin "clang" ''exec /usr/bin/clang "$@"'')
      (writeShellScriptBin "clang++" ''exec /usr/bin/clang++ "$@"'')
      (writeShellScriptBin "clangd" ''
        resource_dir="$(${xcrun} clang -print-resource-dir)" || exit 1
        exec "${llvm.clang-tools}/bin/clangd-unwrapped" \
          --resource-dir="$resource_dir" \
          "$@"
      '')
      (writeShellScriptBin "clang-tidy" ''
        sdk="$(${xcrun} --sdk macosx --show-sdk-path)" || exit 1
        resource_dir="$(${xcrun} clang -print-resource-dir)" || exit 1
        exec "${llvm.clang-tools}/bin/clang-tidy-unwrapped" \
          --extra-arg-before=-isysroot \
          --extra-arg-before="$sdk" \
          --extra-arg-before=-resource-dir \
          --extra-arg-before="$resource_dir" \
          "$@"
      '')
      (writeShellScriptBin "clang-format" ''exec "${llvm.clang-tools}/bin/clang-format-unwrapped" "$@"'')
    ];

    # lldb is Xcode's /usr/bin/lldb: only Apple's signed debugserver can attach
    # to processes on macOS.
    debugger = [ ];

    shellHook = ''
      if sdk="$(${xcrun} --sdk macosx --show-sdk-path 2>/dev/null)"; then
        export DEVELOPER_DIR="$(/usr/bin/env -u DEVELOPER_DIR /usr/bin/xcode-select -p)"
        export SDKROOT="$sdk"
        export CC=/usr/bin/clang
        export CXX=/usr/bin/clang++
        export OBJCXX=/usr/bin/clang++
      else
        echo "ssg: no macOS SDK found; install Xcode or run xcode-select --install" >&2
      fi
    '';
  };

  # The wrapped compiler's system include directories, in search order:
  # libstdc++, clang's builtin headers, then glibc.
  linuxIncludeDirs = ''
    "${llvm.clang}/bin/clang++" -E -x c++ -v - </dev/null 2>&1 \
      | sed -n '/^#include <...> search starts here:$/,/^End of search list\.$/{//!s/^ *//p}'
  '';

  linux = {
    # The wrappers come first: llvm.clang puts the unwrapped clang package,
    # with its own clangd, clang-tidy and clang-format, on PATH after itself.
    packages = [
      (writeShellScriptBin "clangd" ''
        exec "${llvm.clang-tools}/bin/clangd" \
          --query-driver="${llvm.clang}/bin/clang++,${llvm.clang}/bin/clang" \
          "$@"
      '')
      (writeShellScriptBin "clang-tidy" ''
        args=()
        while IFS= read -r dir; do
          args+=(--extra-arg-before=-isystem --extra-arg-before="$dir")
        done < <(${linuxIncludeDirs})
        exec "${llvm.clang-tools}/bin/clang-tidy-unwrapped" "''${args[@]}" "$@"
      '')
      (writeShellScriptBin "clang-format" ''exec "${llvm.clang-tools}/bin/clang-format-unwrapped" "$@"'')
      llvm.clang
    ];

    debugger = [ llvm.lldb ];

    shellHook = ''
      export CC="${llvm.clang}/bin/clang"
      export CXX="${llvm.clang}/bin/clang++"
    '';
  };
in
if stdenv.hostPlatform.isDarwin then
  darwin
else if stdenv.hostPlatform.isLinux then
  linux
else
  throw "ssg: no toolchain for ${stdenv.hostPlatform.system}"
