# Fails when any Nix file is not formatted as `nix fmt` would leave it.
{
  lib,
  runCommand,
  nixfmt,
  src,
}:

let
  nixFiles = lib.fileset.toSource {
    root = src;
    fileset = lib.fileset.fileFilter (file: file.hasExt "nix") src;
  };
in
runCommand "ssg-check-formatting" { nativeBuildInputs = [ nixfmt ]; } ''
  cd ${nixFiles}
  find . -name '*.nix' -print0 | xargs -0 nixfmt --check
  touch "$out"
''
