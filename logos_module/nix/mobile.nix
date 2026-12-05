# Phones (mobile plan M2.4): openmetrics_module for Android and iOS, built by logos-sdk-cpp's
# `mkLogosCppModule` with a `target` (its nix/mobile-module.nix): on x86_64 Linux a derivation per
# Android ABI (API 33, the NDK of logos-sdk-common), on an arm64 Mac an app that builds the framework
# for an iOS device and for the simulator with the host's Xcode (iOS 15.0). Each library passes
# logos-sdk-common's `mobile-audit` (DECISIONS G910). libmicrohttpd is built from nixpkgs' own source
# for the same target, static, with the desktop build's feature flags (HTTP alone, no TLS), in the
# module build's `preConfigure`, where the SDK names the target's compilers.
#
# Also builds the phone contract test executable (`openmetrics_mobile_host`) and formatter unit test
# (`test_openmetrics_format`), plus marker-checked emulator (`test-openmetrics-android`) and iOS
# simulator (`test-openmetrics-ios`) runners (planning ruling 2026-12-05, G933).
{
  pkgs,
  system,
  # The module's sources (logos_module/), the repository's (upstream's formatter), and the bindings.
  src,
  repoSrc,
  generated,
  configDeclaration,
  mobileTestGen,
  mhdFeatureFlags,
  logosSdkCpp,
  mkLogosCppModule,
  # The phone targets this host builds for (logos-sdk-cpp's `lib.<system>.mobileTargets`).
  mobileTargets,
  logosSdkCommon,
  logosCoreNim,
}:
let
  inherit (pkgs) lib;
  mhd = pkgs.libmicrohttpd;

  # Runs in the module build, for its target, before CMake (nix/mobile-module.nix of the SDK names the
  # variables). The archive is nixpkgs' own, which its desktop build uses too.
  mhdPreConfigure = ''
    mhdTmp=$(mktemp -d)
    tar -xzf ${mhd.src} -C "$mhdTmp"
    (
      cd "$mhdTmp/libmicrohttpd-${mhd.version}"
      ./configure --host="$LOGOS_AUTOCONF_HOST" --prefix="$LOGOS_DEPS_PREFIX" \
        --enable-static --disable-shared ${lib.escapeShellArgs mhdFeatureFlags} \
        CC="$LOGOS_CC" AR="$LOGOS_AR" RANLIB="$LOGOS_RANLIB" CFLAGS="$LOGOS_TARGET_CFLAGS -O2"
      make -j4
      make install
    )
    rm -rf "$mhdTmp"
    test -s "$LOGOS_DEPS_PREFIX/lib/libmicrohttpd.a"
    cmakeFlagsArray+=(
      "-DLOGOS_MHD_INCLUDE_DIR=$LOGOS_DEPS_PREFIX/include"
      "-DLOGOS_MHD_STATIC_LIB=$LOGOS_DEPS_PREFIX/lib/libmicrohttpd.a"
    )
  '';

  isAndroid = target: lib.hasSuffix "-android" target;

  moduleFor =
    target:
    mkLogosCppModule {
      inherit system target src;
      pname = "logos-openmetrics-module";
      version = "0.1.2";
      moduleName = "openmetrics_module";
      libName = "logos_openmetrics_module";
      exportsFile = "${generated}/openmetrics_module.${if isAndroid target then "map" else "exp"}";
      placement = "direct";
      sharedRuntime = false;
      cmakeFlags = [
        "-DLOGOS_GENERATED_DIR=${generated}"
        "-DOPENMETRICS_UPSTREAM_DIR=${repoSrc}"
        # Header-only, and found by its own path: the NDK's toolchain file looks for packages in its
        # sysroot alone.
        "-Dnlohmann_json_DIR=${pkgs.nlohmann_json}/share/cmake/nlohmann_json"
      ];
      preConfigure = mhdPreConfigure;
    };

  mockModuleFor =
    {
      target,
      moduleName,
      sourceFile,
    }:
    mkLogosCppModule {
      inherit system target moduleName;
      pname = moduleName;
      version = "0.1.0";
      src = ../tests/mock_provider;
      exportsFile = "${mobileTestGen}/gen/${moduleName}.${if isAndroid target then "map" else "exp"}";
      placement = "direct";
      sharedRuntime = false;
      cmakeFlags = [
        "-DMOCK_MODULE_NAME=${moduleName}"
        "-DMOCK_SOURCE_FILE=${sourceFile}"
        "-DLOGOS_GENERATED_DIR=${mobileTestGen}/gen"
      ];
    };

  abis = {
    x86_64-linux-android = "x86_64";
    aarch64-linux-android = "arm64";
  };
  androidTargets = lib.filter isAndroid mobileTargets;
  iosTargets = lib.filter (t: !isAndroid t) mobileTargets;

  # What a host app links and registers: the library, its linker list (for `lcn-common static-table`),
  # and the module's contract, configuration schema and declaration, as the desktop package has them.
  androidPackages = lib.listToAttrs (
    map (
      target:
      let
        built = moduleFor target;
      in
      lib.nameValuePair "openmetrics-module-android-${abis.${target}}" (
        pkgs.runCommand "openmetrics-module-android-${abis.${target}}" { passthru.moduleLib = built; } ''
          mkdir -p $out/lib
          cp ${built}/lib/liblogos_openmetrics_module.so $out/lib/
          cp ${built}/build.log ${built}/audit.txt $out/
          cp ${generated}/openmetrics_module.map ${generated}/openmetrics_module.lcnbd $out/
          cp ${../openmetrics_module.cddl} $out/openmetrics_module.cddl
          cp ${../openmetrics_module_configuration.cddl} $out/openmetrics_module_configuration.cddl
          cp ${configDeclaration}/configuration-declaration.cbor $out/configuration-declaration.cbor
        ''
      )
    ) androidTargets
  );

  # Android x86_64 contract test + formatter unit test bundle and emulator runner (x86_64-linux only).
  androidTestAttrs = lib.optionalAttrs (system == "x86_64-linux") (
    let
      androidNdk = logosSdkCommon.packages.${system}.android-ndk;
      androidSdk = logosSdkCommon.packages.${system}.android-sdk;
      runtime = logosCoreNim.packages.${system}.logos-runtime-android-x86_64;
      omX86 = moduleFor "x86_64-linux-android";
      mockDataX86 = mockModuleFor {
        target = "x86_64-linux-android";
        moduleName = "mock_data_module";
        sourceFile = ../tests/mock_data_provider.cpp;
      };
      mockTextX86 = mockModuleFor {
        target = "x86_64-linux-android";
        moduleName = "mock_text_module";
        sourceFile = ../tests/mock_text_provider.cpp;
      };
      minApi = "33";
      triple = "x86_64-linux-android";
      ndkBin = "${androidNdk}/libexec/android-sdk/ndk-bundle/toolchains/llvm/prebuilt/linux-x86_64/bin";

      bundle = pkgs.stdenvNoCC.mkDerivation {
        pname = "openmetrics-mobile-test-android-x86_64";
        version = "0.1.2";
        dontUnpack = true;
        nativeBuildInputs = [ pkgs.python3 ];
        buildPhase = ''
          set -euo pipefail
          mkdir -p build/lib build/bin build/obj
          cp ${runtime}/lib/liblogos_runtime.so build/lib/
          cp ${omX86}/lib/liblogos_openmetrics_module.so build/lib/
          cp ${mockDataX86}/lib/libmock_data_module.so build/lib/
          cp ${mockTextX86}/lib/libmock_text_module.so build/lib/
          chmod u+w build/lib/*.so

          # Compile formatter + metrics-checks unit test for Android x86_64.
          ${ndkBin}/clang++ --target=${triple}${minApi} -std=c++20 -O2 -Wall -Wextra \
            -fPIE -pie -static-libstdc++ -Wl,-z,max-page-size=16384 \
            -I${../include} -I${../tests} -I${repoSrc}/src -I${pkgs.nlohmann_json}/include \
            -o build/bin/test_openmetrics_format \
            ${../tests/test_format_main.cpp} \
            ${repoSrc}/src/openmetrics_format.cpp \
            ${repoSrc}/tests/test_openmetrics_format.cpp \
            ${../tests/test_metrics_checks.cpp}

          # Compile lcn-common static-table C files, then link openmetrics_mobile_host (direct_static).
          for cfile in ${mobileTestGen}/static/elf/*_static.c; do
            base=$(basename "$cfile" .c)
            ${ndkBin}/clang --target=${triple}${minApi} -std=c11 -O2 -Wall -Werror -fPIE \
              -I${mobileTestGen}/gen -I${mobileTestGen}/static/elf \
              -c "$cfile" -o "build/obj/$base.o"
          done
          ${ndkBin}/clang++ --target=${triple}${minApi} -std=c++20 -O2 -Wall -Wextra -Wpedantic -Werror \
            -fPIE -pie -static-libstdc++ -pthread \
            -I${logosSdkCpp}/include -I${mobileTestGen}/gen -I${mobileTestGen}/static/elf \
            -o build/bin/openmetrics_mobile_host \
            ${../tests/openmetrics_mobile_host.cpp} \
            ${mobileTestGen}/gen/openmetrics_test_driver_module.cpp \
            build/obj/*_static.o \
            -Lbuild/lib -llogos_runtime -llogos_openmetrics_module -lmock_data_module -lmock_text_module \
            -Wl,-rpath,'$ORIGIN' -Wl,-z,max-page-size=16384

          if ${ndkBin}/llvm-nm -D --undefined-only build/bin/openmetrics_mobile_host \
              | grep -wE 'dlopen|dlsym|dlvsym|android_dlopen_ext'; then
            echo "FAIL: openmetrics_mobile_host references dlopen/dlsym" >&2
            exit 1
          fi

          python3 ${../tests/mobile_config.py} \
            --out build/app-config.cbor \
            --base /data/local/tmp/lcn-openmetrics-m24/run \
            --openmetrics-root "$(cat ${generated}/openmetrics.root)" \
            --openmetrics-cfg-decl ${configDeclaration}/configuration-declaration.cbor \
            --mock-data-root "$(cat ${mobileTestGen}/roots/mock_data.root)" \
            --mock-text-root "$(cat ${mobileTestGen}/roots/mock_text.root)" \
            --metrics-source-root "$(cat ${generated}/lcn_metrics_source.root)"
        '';
        installPhase = ''
          mkdir -p $out
          cp -r build/lib build/bin build/app-config.cbor $out/
          cp ${mockDataX86}/audit.txt $out/mock_data_audit.txt
          cp ${mockTextX86}/audit.txt $out/mock_text_audit.txt
        '';
        dontFixup = true;
      };

      testAndroidApp = pkgs.writeShellApplication {
        name = "test-openmetrics-android";
        meta.description = "Run openmetrics_module formatter and contract tests on the Android API 35 x86_64 emulator";
        runtimeInputs = [
          pkgs.coreutils
          pkgs.gnugrep
          pkgs.gnused
        ];
        text = ''
          sdk=${androidSdk}
          bundle=${bundle}
          systemImage="system-images;android-35;default;x86_64"
          ${builtins.readFile ../tests/run-mobile-android.sh}
        '';
      };
    in
    {
      packages.openmetrics-mobile-test-android-x86_64 = bundle;
      apps.test-openmetrics-android = {
        type = "app";
        program = lib.getExe testAndroidApp;
        inherit (testAndroidApp) meta;
      };
    }
  );

  buildIos = pkgs.writeShellApplication {
    name = "build-ios-openmetrics-module";
    meta.description = "Build openmetrics_module for iOS devices and the simulator with Xcode as frameworks, and audit each";
    text = ''
      # Usage: build-ios-openmetrics-module [DIR]   writes DIR/<target>/logos_openmetrics_module.framework
      # with its build.log and audit.txt, for each iOS target, and beside them the module's ld64 list
      # (openmetrics_module.exports), description and contract (default build/ios-openmetrics).
      mkdir -p "''${1:-build/ios-openmetrics}"
      out=$(cd "''${1:-build/ios-openmetrics}" && pwd)
      status=0
      ${lib.concatMapStrings (target: ''
        ${lib.getExe (moduleFor target)} "$out/${target}" || status=1
      '') iosTargets}
      install -m644 ${generated}/openmetrics_module.exp "$out/openmetrics_module.exports"
      install -m644 ${generated}/openmetrics_module.lcnbd "$out/openmetrics_module.lcnbd"
      install -m644 ${../openmetrics_module.cddl} "$out/openmetrics_module.cddl"
      install -m644 ${../openmetrics_module_configuration.cddl} "$out/openmetrics_module_configuration.cddl"
      install -m644 ${configDeclaration}/configuration-declaration.cbor "$out/configuration-declaration.cbor"
      exit "$status"
    '';
  };

  iosTestAttrs = lib.optionalAttrs (system == "aarch64-darwin") (
    let
      buildRuntime = logosCoreNim.apps.${system}.build-ios-runtime.program;
      buildOpenmetricsSim = lib.getExe (moduleFor "aarch64-apple-ios-sim");
      buildMockDataSim = lib.getExe (
        mockModuleFor {
          target = "aarch64-apple-ios-sim";
          moduleName = "mock_data_module";
          sourceFile = ../tests/mock_data_provider.cpp;
        }
      );
      buildMockTextSim = lib.getExe (
        mockModuleFor {
          target = "aarch64-apple-ios-sim";
          moduleName = "mock_text_module";
          sourceFile = ../tests/mock_text_provider.cpp;
        }
      );

      iosKit = pkgs.runCommand "openmetrics-mobile-test-ios-kit" { } ''
        mkdir -p $out/gen $out/roots
        cp -r ${mobileTestGen}/gen/. $out/gen/
        cp -r ${mobileTestGen}/static/macho/. $out/gen/
        cp ${generated}/openmetrics.root $out/roots/
        cp ${generated}/lcn_metrics_source.root $out/roots/
        cp ${mobileTestGen}/roots/mock_data.root $out/roots/
        cp ${mobileTestGen}/roots/mock_text.root $out/roots/
        cp ${configDeclaration}/configuration-declaration.cbor $out/configuration-declaration.cbor
      '';

      testIosApp = pkgs.writeShellApplication {
        name = "test-openmetrics-ios";
        meta.description = "Build and run openmetrics_module formatter and contract tests on the arm64 iOS Simulator";
        runtimeInputs = [
          pkgs.coreutils
          pkgs.gnugrep
          pkgs.gnused
          pkgs.jq
          pkgs.python3
        ];
        text = ''
          kit=${iosKit}
          buildRuntime=${buildRuntime}
          buildOpenmetricsSim=${buildOpenmetricsSim}
          buildMockDataSim=${buildMockDataSim}
          buildMockTextSim=${buildMockTextSim}
          sdkcpp=${logosSdkCpp}
          nlohmannInc=${pkgs.nlohmann_json}/include
          repoSrc=${repoSrc}
          moduleSrc=${src}
          ${builtins.readFile ../tests/run-mobile-ios.sh}
        '';
      };
    in
    {
      apps.test-openmetrics-ios = {
        type = "app";
        program = lib.getExe testIosApp;
        inherit (testIosApp) meta;
      };
    }
  );
in
{
  packages = androidPackages // (androidTestAttrs.packages or { });
  checks = androidPackages;
  apps =
    lib.optionalAttrs (iosTargets != [ ]) {
      build-ios-openmetrics-module = {
        type = "app";
        program = lib.getExe buildIos;
        inherit (buildIos) meta;
      };
    }
    // (androidTestAttrs.apps or { })
    // (iosTestAttrs.apps or { });
}
