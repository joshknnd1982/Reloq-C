# ReLoq C on NixOS and Sona Linux.
#
#   nix-build -E 'with import <nixpkgs> { }; callPackage ./package.nix { }'
#
# What it installs:
#   bin/sd_reloq            the Speech Dispatcher module (speechd/)
#   bin/reloq-voice-setup   adds the voices to your own Speech Dispatcher
#   bin/reloq-settings      the engine's own settings
#   bin/reloq-linda-setup   adds the synthesizer add-on to Linda, for yourself
#   share/linda/addons/reloqC   that add-on
#   share/reloq-c/dictionaries  the community's dictionaries, for the module
#   lib/libreloq_eci.so, include/reloq_eci.h   the library
# The dictionaries are the ones in this repository: nothing is downloaded.
# nixos-module.nix adds the voices for everybody on a computer.
{ lib, stdenv, pkg-config, python3, coreutils, speechd, glib }:

stdenv.mkDerivation {
  pname = "reloq-c";
  version = builtins.head (builtins.match ".*\nversion = \"([0-9.]+)\".*"
    (builtins.readFile ./addon/synth/manifest.ini));
  src = lib.cleanSource ./.;

  nativeBuildInputs = [ pkg-config python3 ];
  buildInputs = [ speechd glib ];
  enableParallelBuilding = true;
  makeFlags = [ "-C" "eci" ];
  buildFlags = [ "libreloq_eci.so" "sd_reloq" ];
  # the engine is link-time optimised, and plain ar cannot index such objects
  preBuild = "export AR=${stdenv.cc.cc}/bin/gcc-ar; makeFlagsArray+=(AR=$AR)";

  postPatch = ''
    patchShebangs speechd linux addon eci
  '';

  postBuild = ''
    python3 - <<END
    import sys
    from pathlib import Path
    sys.path.insert(0, "addon")
    import build_synth
    build_synth.build(Path("linda.zip").resolve(), Path("eci/libreloq_eci.so").resolve(),
                      refresh_dictionaries=False, platform="linux")
    import zipfile                      # unzip cannot read its LZMA parts
    zipfile.ZipFile("linda.zip").extractall("linda-addon")
    END
  '';

  doCheck = true;
  checkTarget = "speechd-test";
  RELOQ_SLOWEST = "5";                   # speed is measured apart, not while a computer builds

  installPhase = ''
    runHook preInstall
    make -C eci speechd-install install-lib PREFIX=$out \
      SPEECHD_MODULEDIR=$out/libexec/speech-dispatcher-modules \
      SPEECHD_CONFDIR=$out/etc/speech-dispatcher/modules
    ln -s $out/libexec/speech-dispatcher-modules/sd_reloq $out/bin/sd_reloq
    mkdir -p $out/share/linda/addons/reloqC
    cp -r linda-addon/. $out/share/linda/addons/reloqC/
    test -s $out/share/linda/addons/reloqC/synthDrivers/reloqC/libreloq_eci.so
    install -Dm644 LICENSE NOTICE -t $out/share/doc/reloq-c
    install -Dm644 vendor/openevv61/LICENSE $out/share/doc/reloq-c/OpenEVV-LICENSE
    install -Dm644 vendor/openevv61/NOTICE $out/share/doc/reloq-c/OpenEVV-NOTICE
    for f in voice-setup linda-setup settings; do
      substitute nix/$f.sh $out/bin/reloq-$f \
        --subst-var-by shell ${stdenv.shell} --subst-var out \
        --subst-var-by coreutils ${coreutils} --subst-var-by module reloq \
        --subst-var-by command reloq --subst-var-by title "ReLoq C" \
        --subst-var-by addon reloqC
      chmod 755 $out/bin/reloq-$f
    done
    mkdir -p $out/share/applications
    substitute nix/voice-setup.desktop $out/share/applications/reloq-voice-setup.desktop \
      --subst-var-by command reloq --subst-var-by title "ReLoq C"
    runHook postInstall
  '';

  passthru.speechdModules = [ "reloq" ];

  meta = {
    description = "ReLoq C speech synthesizer in sixteen language variants, for Speech Dispatcher and Linda";
    homepage = "https://github.com/joshknnd1982/Reloq-C";
    license = lib.licenses.gpl3Plus;
    platforms = [ "x86_64-linux" ];
  };
}
