{
  description = "Native compact Nix build logs for humans and coding agents";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/2786a2a72088ecf32aea5b3ec52099e6a7cff78f";
    nixpkgs-dev.url = "github:NixOS/nixpkgs/619c39f6eac5d1ed6b8f073a9414baf7034b2356";
  };

  outputs = { self, nixpkgs, nixpkgs-dev }:
    let
      systems = import ./systems.nix;
      forAllSystems = nixpkgs.lib.genAttrs systems;
      packageForSystem = target:
        if builtins.elem target systems then self.packages.${target}.default
        else throw "nix-compact supports ${builtins.concatStringsSep ", " systems}; requested ${target}";
    in {
      lib = {
        supportedNixVersion = "2.36.0";
        supportedSystems = systems;
        mkPackage = import ./package;
        mkCoreCheck = import ./package/core-check.nix;
        mkNativeCheck = import ./package/native-check.nix;
      };

      packages = forAllSystems (system: {
        nix-compact = self.lib.mkPackage { pkgs = nixpkgs.legacyPackages.${system}; };
        default = self.packages.${system}.nix-compact;
      });

      apps = forAllSystems (system: {
        default = {
          type = "app";
          program = "${self.packages.${system}.default}/bin/nix";
          meta.description = "Run Nix with compact build output and full local log capture";
        };
      });

      nixosModules.default = import ./modules/nixos.nix { inherit packageForSystem; };
      devenvModules.default = { pkgs, lib, ... }: {
        packages = [ (lib.hiPrio (packageForSystem pkgs.stdenv.hostPlatform.system)) ];
      };

      devShells = forAllSystems (system:
        let
          pkgs = nixpkgs.legacyPackages.${system};
          development = import ./dev-environment.nix { inherit pkgs; };
        in {
          default = pkgs.mkShell ({ packages = development.packages; } // development.env);
        });

      checks = forAllSystems (system:
        let pkgs = nixpkgs.legacyPackages.${system}; in {
          core = self.lib.mkCoreCheck { inherit pkgs; };
          native = self.lib.mkNativeCheck { inherit pkgs; package = self.packages.${system}.default; };
          native-development = self.lib.mkNativeCheck { pkgs = nixpkgs-dev.legacyPackages.${system}; };
        } // nixpkgs.lib.optionalAttrs (system == "x86_64-linux") {
          # NixOS module evaluation is platform-independent; one Linux system suffices.
          configuration = import ./checks/configuration.nix {
            inherit nixpkgs;
            module = self.nixosModules.default;
            package = self.packages.${system}.default;
          };
        });
    };
}
