{ pkgs }:
assert pkgs.lib.assertMsg (builtins.elem pkgs.stdenv.hostPlatform.system (import ../systems.nix))
  "nix-compact supports ${builtins.concatStringsSep ", " (import ../systems.nix)}; requested ${pkgs.stdenv.hostPlatform.system}";
# Nixpkgs ships 2.36 as `nixVersions.nix_2_36` rather than its default `nix`.
assert pkgs.lib.assertMsg (pkgs ? nixVersions && pkgs.nixVersions ? nix_2_36)
  "nix-compact supports Nix 2.36.0; the supplied package set has no nixVersions.nix_2_36";
# Nixpkgs marks platform-specific downstream patches with a `+N` suffix.
assert pkgs.lib.assertMsg (builtins.head (builtins.split "\\+" pkgs.nixVersions.nix_2_36.version) == "2.36.0")
  "nix-compact supports Nix 2.36.0; use its pinned flake package or a compatible package set";
let
  # Devenv's evaluation cache tracks readFile dependencies. Force a read as well
  # as copying the path so editing a header invalidates a cached shell selection.
  header = path: assert builtins.isPath path; builtins.seq (builtins.readFile path) path;
  # Override only the native CLI component; do not fork daemon libraries or
  # substitute a PATH wrapper. Source edits deliberately fail on upstream drift.
  patched = pkgs.nixVersions.nix_2_36.overrideScope (_final: previous: {
    # Upstream tests validate raw CLI compatibility; our checks exercise compact
    # defaults. The completion assertion must include the newly added command.
    nix-functional-tests = previous.nix-functional-tests.overrideAttrs (old: {
      NIX_COMPACT_LOG = "0";
      postPatch = (old.postPatch or "") + ''
        substituteInPlace completions.sh \
          --replace-fail ${pkgs.lib.escapeShellArg "normal\\nbuild\\t"} ${pkgs.lib.escapeShellArg "normal\\nbuild\\t\\nbuild-log\\t"}
      '';
    });
    nix-cli = previous.nix-cli.overrideAttrs (old: {
      postPatch = (old.postPatch or "") + ''
        mkdir compact
        cp ${header ./archive.hh} compact/archive.hh
        cp ${header ./classify.hh} compact/classify.hh
        cp ${header ./session.hh} compact/session.hh
        cp ${header ./reader.hh} compact/reader.hh
        cp ${header ./native.hh} compact/native.hh
        substituteInPlace main.cc \
          --replace-fail '#include "self-exe.hh"' '#include "self-exe.hh"
        #include "compact/native.hh"' \
          --replace-fail '    NixArgs args;' '    NixArgs args;
            bool explicitLogFormat = false;
            args.addFlag({.longName = "log-format", .description = "Select the native log format and disable compact capture.",
                .labels = {"format"}, .handler = {[&](std::string format) {
                    explicitLogFormat = true; setLogFormat(format);
                }}});' \
          --replace-fail '    applyJSONLogger();' '    if (args.command && args.command->first == "build" && !args.helpRequested && !args.completions
                && !explicitLogFormat && !logger->isVerbose() && !settings.verboseBuild && getEnv("NIX_COMPACT_LOG").value_or("1") != "0")
                compact::start();
            applyJSONLogger();' \
          --replace-fail '    return nix::handleExceptions(argv[0], [&]() { nix::mainWrapped(argc, argv); });' '    int result = nix::handleExceptions(argv[0], [&]() { nix::mainWrapped(argc, argv); });
            nix::compact::finish(result);
            return result;'
      '';
    });
  });
in patched
