# The development shell: the platform's C++ toolchain plus the build, task,
# hook and Nix tools shared by every system.
{
  lib,
  callPackage,
  mkShellNoCC,
  ccache,
  cmake,
  doctest,
  git,
  glaze,
  hk,
  just,
  ninja,
  nixd,
  nixfmt,
}:

let
  toolchain = callPackage ./toolchain.nix { };
in
# No default compiler: each platform's toolchain supplies its own, and
# stdenv's would otherwise come first on PATH and set its own flags.
mkShellNoCC {
  packages = toolchain.packages ++ [
    ccache
    cmake
    git
    hk
    just
    ninja
    nixd
    nixfmt
  ];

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
