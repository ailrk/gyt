{
  description = "gyt - version control for binary content (C, no dependencies)";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/48652e9d5aea46e555b3df87354280d4f29cd3a3";

  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" ];
      forAll = f: nixpkgs.lib.genAttrs systems (system: f nixpkgs.legacyPackages.${system});
    in
    {
      packages = forAll (pkgs: rec {
        gyt = pkgs.stdenv.mkDerivation {
          pname = "gyt";
          version = "0.1.0";
          src = pkgs.lib.cleanSource ./.;
          nativeBuildInputs = [ pkgs.just ];
          buildPhase = ''
            runHook preBuild
            just cc=$CC dist dist/gyt
            runHook postBuild
          '';
          doCheck = true;
          checkPhase = "sh tests/run.sh dist/gyt";
          installPhase = "install -Dm755 dist/gyt $out/bin/gyt";
          meta.mainProgram = "gyt";
        };
        default = gyt;
      });

      devShells = forAll (pkgs: {
        default = pkgs.mkShell {
          packages = with pkgs; [ just clang clang-tools gdb ];
        };
      });

      formatter = forAll (pkgs: pkgs.nixfmt-rfc-style);
    };
}
