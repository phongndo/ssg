{
  description = "ssg, a fast keyboard-driven window manager for macOS";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs =
    { self, nixpkgs }:
    let
      # ssg runs only on macOS. The Linux shells build and test the
      # platform-independent core and run the same tools, so work can move
      # between machines. nixpkgs dropped x86_64-darwin in 26.11.
      systems = [
        "aarch64-darwin"
        "aarch64-linux"
        "x86_64-linux"
      ];
      forAllSystems = f: nixpkgs.lib.genAttrs systems (system: f nixpkgs.legacyPackages.${system});
    in
    {
      # The released binary, which nix/release.json pins. The release workflow
      # writes that file, so until the first release there is no package.
      packages.aarch64-darwin = nixpkgs.lib.optionalAttrs (builtins.pathExists ./nix/release.json) rec {
        ssg = nixpkgs.legacyPackages.aarch64-darwin.callPackage ./nix/release.nix { };
        default = ssg;
      };

      overlays.default = final: _prev: {
        ssg = final.callPackage ./nix/release.nix { };
      };

      homeModules.default = import ./nix/home-module.nix self.packages;

      devShells = forAllSystems (pkgs: {
        default = pkgs.callPackage ./nix/devshell.nix { };
        ci = pkgs.callPackage ./nix/devshell.nix { kind = "ci"; };
        build = pkgs.callPackage ./nix/devshell.nix { kind = "build"; };
      });

      formatter = forAllSystems (pkgs: pkgs.nixfmt-tree);

      checks = forAllSystems (pkgs: {
        devshell = self.devShells.${pkgs.stdenv.hostPlatform.system}.default;
        formatting = pkgs.callPackage ./nix/check-formatting.nix { src = ./.; };
      });
    };
}
