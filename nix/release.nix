# The released ssg, from the hash the Release workflow records in
# release.json. It is downloaded, not built: macOS keeps ssg's Accessibility
# grant across updates only for builds signed with the release certificate.
{
  lib,
  stdenvNoCC,
  fetchurl,
}:

let
  release = lib.importJSON ./release.json;
in
stdenvNoCC.mkDerivation {
  pname = "ssg";
  inherit (release) version;

  src = fetchurl { inherit (release) url sha256; };

  dontConfigure = true;
  dontBuild = true;
  # Stripping or patching would break the signature.
  dontFixup = true;

  installPhase = ''
    runHook preInstall
    mkdir -p "$out"
    cp -R bin libexec share "$out/"
    install -Dm644 -t "$out/share/doc/ssg" LICENSE README.md THIRD_PARTY_LICENSES
    runHook postInstall
  '';

  doInstallCheck = true;
  installCheckPhase = ''
    [ "$("$out/bin/ssg" --version)" = "ssg ${release.version}" ]
    /usr/bin/codesign --verify --strict "$out/libexec/ssg.app"
  '';

  meta = {
    description = "Fast, keyboard-driven window manager for macOS, scriptable from Lua";
    homepage = "https://github.com/phongndo/ssg";
    changelog = "https://github.com/phongndo/ssg/blob/v${release.version}/CHANGELOG.md";
    license = lib.licenses.mit;
    mainProgram = "ssg";
    platforms = lib.platforms.darwin;
    sourceProvenance = [ lib.sourceTypes.binaryNativeCode ];
  };
}
