# The development shells, all with the same versions of what they share:
#
#   full    everything, with the debugger and editor servers
#   ci      what `just lint` and `just tidy` need too
#   build   only what builds and tests ssg: a tenth of the download
#
# git is in the first alone, since on macOS it brings Python and all of LLVM.
{
  kind ? "full",
  lib,
  callPackage,
  mkShellNoCC,
  ccache,
  cmake,
  doctest,
  git,
  glaze,
  jq,
  hk,
  just,
  ninja,
  nixd,
  nixfmt,
  actionlint,
  lua-language-server,
  shellcheck,
  shfmt,
}:

let
  toolchain = callPackage ./toolchain.nix { };
in
# No default compiler: each platform's toolchain supplies its own, and
# stdenv's would otherwise come first on PATH and set its own flags.
mkShellNoCC {
  # The tools come before the compiler: llvm.clang puts the unwrapped clang
  # package, with its own clangd, clang-tidy and clang-format, on PATH after
  # itself.
  packages =
    lib.optionals (kind != "build") (
      toolchain.tools
      ++ [
        # just lint
        actionlint
        lua-language-server
        nixfmt
        shellcheck
        shfmt
      ]
    )
    ++ toolchain.compiler
    ++ [
      ccache
      cmake
      jq
      just
      ninja
    ]
    ++ lib.optionals (kind == "full") (
      toolchain.debugger
      ++ [
        git
        hk
        nixd
      ]
    );

  # Libraries ssg builds against (Lua is vendored in third_party). Without
  # stdenv's compiler nothing fills CMAKE_PREFIX_PATH, so it is set here for
  # find_package.
  CMAKE_PREFIX_PATH = lib.concatMapStringsSep ":" lib.getDev [
    doctest
    glaze
  ];

  CMAKE_GENERATOR = "Ninja";
  CMAKE_EXPORT_COMPILE_COMMANDS = "ON";

  inherit (toolchain) shellHook;
}
