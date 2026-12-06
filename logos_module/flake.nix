# openmetrics_module's Logos Core C++20 SDK flake (`logos_module/`).
#
# Keeps upstream `openmetrics-module` root files (`src/`, `interfaces/`, `tests/`,
# `CMakeLists.txt`, `flake.nix`, `metadata.json`) untouched while building the
# Logos Core native module against `logos-sdk-cpp` + `logos-sdk-common`.
{
  description = "openmetrics_module: OpenMetrics exporter as a Logos Core C++20 module";

  inputs = {
    logos-sdk-common.url = "github:logos-co/logos-sdk-common/e701e580de3b497ed4d1d22a11bc7292c000124c";
    logos-sdk-cpp = {
      url = "github:logos-co/logos-sdk-cpp/25e33c3eb0cb4cb97b3d798373dee7a791fa68ff";
      inputs.logos-sdk-common.follows = "logos-sdk-common";
    };
    # Runtime / daemon test harness inputs pinned to match logos-core-nim v0.5.2 and
    # logosd-nim 0.5.2 (01d0ffca), both on v0.1.11 common + v0.2.12 sdk-nim.
    logos-sdk-common-core.url = "github:logos-co/logos-sdk-common/e701e580de3b497ed4d1d22a11bc7292c000124c";
    logos-sdk-nim-core = {
      url = "github:logos-co/logos-sdk-nim/ca32af69b9e5ca02d594635117820c82f8b9da66";
      inputs.logos-sdk-common.follows = "logos-sdk-common-core";
    };
    logos-core-nim = {
      url = "github:logos-co/logos-core-nim/v0.5.2";
      inputs.logos-sdk-common.follows = "logos-sdk-common-core";
      inputs.logos-sdk-nim.follows = "logos-sdk-nim-core";
    };
    logos-sdk-common-daemon.url = "github:logos-co/logos-sdk-common/e701e580de3b497ed4d1d22a11bc7292c000124c";
    logos-sdk-nim = {
      url = "github:logos-co/logos-sdk-nim/ca32af69b9e5ca02d594635117820c82f8b9da66";
      inputs.logos-sdk-common.follows = "logos-sdk-common-daemon";
    };
    logosd-nim = {
      url = "github:logos-co/logosd-nim/01d0ffca3e6590feed0ac67a0f00dc07cc32cc5f";
      inputs.logos-sdk-common.follows = "logos-sdk-common-daemon";
      inputs.logos-sdk-nim.follows = "logos-sdk-nim";
      inputs.logos-core-nim.follows = "logos-core-nim";
    };
    nixpkgs.follows = "logos-sdk-common/nixpkgs";
  };

  outputs =
    {
      self,
      nixpkgs,
      logos-sdk-common,
      logos-sdk-common-core,
      logos-sdk-nim-core,
      logos-sdk-common-daemon,
      logos-sdk-nim,
      logos-core-nim,
      logosd-nim,
      logos-sdk-cpp,
    }:
    let
      inherit (nixpkgs) lib;
      systems = [
        "x86_64-linux"
        "aarch64-linux"
        "aarch64-darwin"
      ];
      forAllSystems = f: lib.genAttrs systems f;

      perSystem =
        system:
        let
          pkgs = nixpkgs.legacyPackages.${system};
          isDarwin = pkgs.stdenv.hostPlatform.isDarwin;
          ext = if isDarwin then "dylib" else "so";
          expExt = if isDarwin then "exp" else "map";
          stdenv = if isDarwin then pkgs.llvmPackages_21.stdenv else pkgs.gcc15Stdenv;

          lcnCommon = logos-sdk-common.packages.${system}.lcn-common;
          lcnConform = logos-sdk-common.packages.${system}.lcn-conform;
          logosSdkCpp = logos-sdk-cpp.packages.${system}.logos-sdk-cpp;
          logosd = logosd-nim.packages.${system}.logosd;
          logosctl = logosd-nim.packages.${system}.logosctl;

          # Full repository tree root (needed to compile upstream `../src/openmetrics_format.cpp`
          # and `../tests/test_openmetrics_format.cpp` without modifying upstream files).
          repoSrc = self.sourceInfo;
          metricsSourceCddl = "${logos-sdk-common}/logos_sdk_common/contracts/lcn_metrics_source.cddl";

          # Minimal HTTP-only static PIC `libmicrohttpd` so `liblogos_openmetrics_module.{so,dylib}`
          # embeds MHD cleanly with zero dynamic non-glibc dependencies and passes
          # `logos-module-check --lang cpp --placement direct`.
          # The features left out, here and in the phones' builds (nix/mobile.nix): HTTP alone.
          mhdFeatureFlags = [
            "--disable-https"
            "--disable-curl"
            "--disable-examples"
            "--disable-doc"
            "--disable-spdy"
            "--disable-dauth"
            "--disable-bauth"
            "--disable-httpupgrade"
            "--disable-postprocessor"
          ];
          libmicrohttpdStaticPic = pkgs.libmicrohttpd.overrideAttrs (old: {
            pname = "libmicrohttpd-static-pic";
            outputs = [ "out" ];
            buildInputs = [ ];
            configureFlags = [
              "--enable-static"
              "--disable-shared"
            ] ++ mhdFeatureFlags;
            env = (old.env or { }) // {
              CFLAGS = "-O2 -fPIC";
            };
            doCheck = false;
            dontDisableStatic = true;
            meta = (old.meta or { }) // {
              outputsToInstall = [ "out" ];
            };
          });

          # 1. Describe `openmetrics_module.cddl` (+ configuration schema) and `lcn_metrics_source.cddl`,
          #    render C++20 provider bindings and typed consumer client, and embed the deterministic
          #    CBOR schema response for `lcn.metrics_source`.
          generated = pkgs.runCommand "openmetrics-module-generated"
            {
              nativeBuildInputs = [
                lcnCommon
                logosSdkCpp
                pkgs.python3
              ];
            }
            ''
              set -euo pipefail
              mkdir -p $out

              # Provider contract + configuration schema
              lcn-common describe \
                --configuration:${./openmetrics_module_configuration.cddl} \
                --configuration-root:openmetrics.config.configuration \
                --out:$out \
                ${./openmetrics_module.cddl}
              logos-cpp-gen render $out/openmetrics_module.lcnbd --out:$out

              # Shared `lcn.metrics_source` consumer contract + typed C++20 client
              lcn-common describe --out:$out ${metricsSourceCddl}
              logos-cpp-gen render $out/lcn_NS_metrics_source.lcnbd --out:$out
              logos-cpp-gen client $out/lcn_NS_metrics_source.lcnbd --out:$out

              # Deterministic CBOR schema response for `materialize_route`
              python3 ${./tools/embed_schema_cbor.py} ${metricsSourceCddl} $out/lcn_metrics_source_schema.hpp

              # Extract 32-byte hex schema roots from generated C headers (big-endian 4x uint64)
              python3 - "$out/openmetrics_module_types.h" "LOGOS_DOCUMENT_openmetrics_ROOT" "$out/openmetrics.root" <<'PY'
              import re, sys
              text = open(sys.argv[1]).read()
              prefix = sys.argv[2]
              words = [re.search(rf"#define {prefix}_{i} 0x([0-9a-fA-F]+)ULL", text).group(1).zfill(16) for i in range(4)]
              open(sys.argv[3], "w").write("".join(words).lower())
              PY

              python3 - "$out/lcn_NS_metrics_source_types.h" "LOGOS_DOCUMENT_lcn_NS_metrics_source_ROOT" "$out/lcn_metrics_source.root" <<'PY'
              import re, sys
              text = open(sys.argv[1]).read()
              prefix = sys.argv[2]
              words = [re.search(rf"#define {prefix}_{i} 0x([0-9a-fA-F]+)ULL", text).group(1).zfill(16) for i in range(4)]
              open(sys.argv[3], "w").write("".join(words).lower())
              PY

              test -s $out/openmetrics_module.lcnbd
              test -s $out/openmetrics_module.hpp
              test -s $out/openmetrics_module_module.cpp
              test -s $out/openmetrics_module.${expExt}
              test -s $out/lcn_NS_metrics_source_client.hpp
              test -s $out/lcn_metrics_source_schema.hpp
            '';

          # 2. Generate `configuration-declaration.cbor` (and `conform-config-input.hex`
          #    for `lcn-conform check --config:...`) from `openmetrics_module_configuration.cddl`
          #    and the generated `configuration_roots`.
          configDeclaration = stdenv.mkDerivation {
            name = "openmetrics-module-config-declaration";
            dontUnpack = true;
            buildPhase = ''
              set -eo pipefail
              c++ -std=c++20 -O2 -Wall -Wextra -Wpedantic -Werror \
                -I${logosSdkCpp}/include \
                -I${generated} \
                -o gen_config_decl ${./tools/gen_config_decl.cpp}
              ./gen_config_decl ${./openmetrics_module_configuration.cddl} \
                configuration-declaration.cbor \
                conform-config-input.hex
              test -s configuration-declaration.cbor
              test -s conform-config-input.hex
            '';
            installPhase = ''
              install -Dm644 configuration-declaration.cbor $out/configuration-declaration.cbor
              install -Dm644 conform-config-input.hex $out/conform-config-input.hex
            '';
          };

          # 3. Build `liblogos_openmetrics_module.{so,dylib}` via `mkLogosCppModule`
          #    (automatically runs `logos-module-check --lang cpp --placement direct` in checkPhase
          #    and provides `passthru.conformCheck` via `lcn-conform`).
          moduleLib = logos-sdk-cpp.lib.mkLogosCppModule {
            inherit system stdenv;
            pname = "logos-openmetrics-module";
            version = "0.1.2";
            src = ./.;
            moduleName = "openmetrics_module";
            libName = "logos_openmetrics_module";
            exportsFile = "${generated}/openmetrics_module.${expExt}";
            descFile = "${generated}/openmetrics_module.lcnbd";
            placement = "direct";
            sharedRuntime = false;
            extraNativeBuildInputs = [ pkgs.nlohmann_json ];
            cmakeFlags = [
              "-DLOGOS_GENERATED_DIR=${generated}"
              "-DOPENMETRICS_UPSTREAM_DIR=${repoSrc}"
              "-DLOGOS_MHD_INCLUDE_DIR=${libmicrohttpdStaticPic}/include"
              "-DLOGOS_MHD_STATIC_LIB=${libmicrohttpdStaticPic}/lib/libmicrohttpd.a"
            ];
          };

          # 3b. Conformance check via `lcn-conform` with a minimal valid `configuration_input`
          #     envelope (`{ "port": 0, "targets": [] }`, `value_revision: 1`, matching commitment).
          conformCheck = pkgs.runCommand "openmetrics-module-conform" { } ''
            set -euo pipefail
            ${lcnConform}/bin/lcn-conform check \
              "${moduleLib}/lib/liblogos_openmetrics_module.${ext}" \
              --module:openmetrics_module \
              --desc:${generated}/openmetrics_module.lcnbd \
              --config:"$(cat ${configDeclaration}/conform-config-input.hex)" \
              | tee report.txt
            mkdir -p $out
            cp report.txt $out/
          '';

          # 4. Exported package layout (matches storage/delivery/rln module conventions).
          openmetrics-module = pkgs.runCommand "openmetrics-module"
            {
              passthru = {
                inherit moduleLib generated configDeclaration conformCheck;
              };
            }
            ''
              set -euo pipefail
              mkdir -p $out/lib
              cp ${moduleLib}/lib/liblogos_openmetrics_module.${ext} $out/lib/
              cp ${./openmetrics_module.cddl} $out/openmetrics_module.cddl
              cp ${./openmetrics_module_configuration.cddl} $out/openmetrics_module_configuration.cddl
              cp ${configDeclaration}/configuration-declaration.cbor $out/configuration-declaration.cbor
              cp ${generated}/openmetrics_module.lcnbd $out/openmetrics_module.lcnbd
            '';

          # 5. Upstream C++ format unit tests (`../../tests/test_openmetrics_format.cpp`) and the
          #    checks on providers' metrics (`tests/test_metrics_checks.cpp`).
          testOpenmetricsFormat = stdenv.mkDerivation {
            name = "test-openmetrics-format";
            dontUnpack = true;
            buildPhase = ''
              set -eo pipefail
              c++ -std=c++20 -O2 -Wall -Wextra \
                -I${./include} \
                -I${./tests} \
                -I${repoSrc}/src \
                -I${pkgs.nlohmann_json}/include \
                -o test_openmetrics_format \
                ${./tests/test_format_main.cpp} \
                ${repoSrc}/src/openmetrics_format.cpp \
                ${repoSrc}/tests/test_openmetrics_format.cpp \
                ${./tests/test_metrics_checks.cpp}
              ./test_openmetrics_format | tee report.txt
            '';
            installPhase = ''
              mkdir -p $out
              cp report.txt $out/
            '';
          };

          # 6. Build mock `lcn.metrics_source` providers (`mock_data_module` + `mock_text_module`)
          #    for the real hosted end-to-end scrape test under `logosd`.
          mockProviders = stdenv.mkDerivation {
            name = "openmetrics-mock-providers";
            dontUnpack = true;
            nativeBuildInputs = [
              lcnCommon
              logosSdkCpp
              pkgs.python3
            ];
            buildPhase = ''
              set -eo pipefail
              mkdir -p gen build/lib
              MS_ROOT=$(cat ${generated}/lcn_metrics_source.root)

              cat > gen/mock_data_module.cddl <<EOF
              ; -- metadata --
              _module = "mock_data_module"
              _implements = [
                h'$MS_ROOT',
              ]

              mockdata.ping_request = {}
              mockdata.ping_response = { ok: bool }
              EOF

              cat > gen/mock_text_module.cddl <<EOF
              ; -- metadata --
              _module = "mock_text_module"
              _implements = [
                h'$MS_ROOT',
              ]

              mocktext.ping_request = {}
              mocktext.ping_response = { ok: bool }
              EOF

              lcn-common describe --interface:${metricsSourceCddl} --out:gen gen/mock_data_module.cddl
              logos-cpp-gen render gen/mock_data_module.lcnbd --out:gen

              lcn-common describe --interface:${metricsSourceCddl} --out:gen gen/mock_text_module.cddl
              logos-cpp-gen render gen/mock_text_module.lcnbd --out:gen

              python3 - gen/mock_data_module_types.h "LOGOS_DOCUMENT_mockdata_ROOT" build/mock_data.root <<'PY'
              import re, sys
              text = open(sys.argv[1]).read()
              prefix = sys.argv[2]
              words = [re.search(rf"#define {prefix}_{i} 0x([0-9a-fA-F]+)ULL", text).group(1).zfill(16) for i in range(4)]
              open(sys.argv[3], "w").write("".join(words).lower())
              PY

              python3 - gen/mock_text_module_types.h "LOGOS_DOCUMENT_mocktext_ROOT" build/mock_text.root <<'PY'
              import re, sys
              text = open(sys.argv[1]).read()
              prefix = sys.argv[2]
              words = [re.search(rf"#define {prefix}_{i} 0x([0-9a-fA-F]+)ULL", text).group(1).zfill(16) for i in range(4)]
              open(sys.argv[3], "w").write("".join(words).lower())
              PY

              cxxflags="-std=c++20 -O2 -Wall -Wextra -Wpedantic -Werror -pthread -fPIC -fvisibility=hidden -fvisibility-inlines-hidden"
              ${lib.optionalString (!isDarwin) ''cxxflags="$cxxflags -fno-gnu-unique"''}
              inc="-I${logosSdkCpp}/include -Igen"

              build_mock() {
                local mod="$1"
                local src="$2"
                ${if isDarwin then ''
                  c++ $cxxflags $inc -dynamiclib \
                    -Wl,-exported_symbols_list,"gen/''${mod}.exp" \
                    -o "build/lib/lib''${mod}.${ext}" \
                    "gen/''${mod}_module.cpp" "$src"
                '' else ''
                  c++ $cxxflags $inc -shared -static-libstdc++ -static-libgcc \
                    -Wl,--exclude-libs,ALL \
                    -Wl,--version-script="gen/''${mod}.map" \
                    -Wl,-z,defs \
                    -o "build/lib/lib''${mod}.${ext}" \
                    "gen/''${mod}_module.cpp" "$src"
                ''}
                logos-module-check "build/lib/lib''${mod}.${ext}" \
                  --exports "gen/''${mod}.${expExt}" --lang cpp --placement direct
              }

              build_mock mock_data_module ${./tests/mock_data_provider.cpp}
              build_mock mock_text_module ${./tests/mock_text_provider.cpp}
            '';
            installPhase = ''
              mkdir -p $out/lib
              cp build/lib/* $out/lib/
              cp build/*.root $out/
            '';
          };

          # 7. Real end-to-end hosted scrape test under `logosd` + `logosctl`.
          hostedScrapeE2e = pkgs.runCommand "openmetrics-hosted-scrape-e2e"
            {
              nativeBuildInputs = [
                pkgs.python3
                pkgs.b3sum
                logosd
                logosctl
              ];
            }
            ''
              set -euo pipefail
              mkdir -p $out
              python3 ${./tests/run_hosted_e2e.py} \
                --logosd ${lib.getExe logosd} \
                --logosctl ${lib.getExe logosctl} \
                --module-host ${logosd}/libexec/logos-core/logos-module-host \
                --b3sum ${lib.getExe pkgs.b3sum} \
                --openmetrics-lib ${openmetrics-module}/lib/liblogos_openmetrics_module.${ext} \
                --openmetrics-root "$(cat ${generated}/openmetrics.root)" \
                --openmetrics-cfg-decl ${openmetrics-module}/configuration-declaration.cbor \
                --mock-data-lib ${mockProviders}/lib/libmock_data_module.${ext} \
                --mock-data-root "$(cat ${mockProviders}/mock_data.root)" \
                --mock-text-lib ${mockProviders}/lib/libmock_text_module.${ext} \
                --mock-text-root "$(cat ${mockProviders}/mock_text.root)" \
                --metrics-source-root "$(cat ${generated}/lcn_metrics_source.root)" \
                2>&1 | tee $out/report.txt
            '';
          # 7b. Generated bindings, typed clients, embedded schemas, and lcn-common static tables
          #     for the direct_static contract test (`openmetrics_mobile_host`, G933).
          mobileTestGen = pkgs.runCommand "openmetrics-mobile-test-gen"
            {
              nativeBuildInputs = [
                lcnCommon
                logosSdkCpp
                pkgs.python3
              ];
            }
            ''
              set -euo pipefail
              mkdir -p $out/gen $out/roots $out/static/elf $out/static/macho $out/lists
              MS_ROOT=$(cat ${generated}/lcn_metrics_source.root)

              cp ${generated}/openmetrics_module.hpp $out/gen/
              cp ${generated}/openmetrics_module_types.h $out/gen/
              cp ${generated}/openmetrics_module.map $out/lists/openmetrics_module.map
              cp ${generated}/openmetrics_module.exp $out/lists/openmetrics_module.exports
              logos-cpp-gen client ${generated}/openmetrics_module.lcnbd --out:$out/gen

              cat > $out/gen/mock_data_module.cddl <<EOF
              ; -- metadata --
              _module = "mock_data_module"
              _implements = [
                h'$MS_ROOT',
              ]

              mockdata.ping_request = {}
              mockdata.ping_response = { ok: bool }
              EOF

              cat > $out/gen/mock_text_module.cddl <<EOF
              ; -- metadata --
              _module = "mock_text_module"
              _implements = [
                h'$MS_ROOT',
              ]

              mocktext.ping_request = {}
              mocktext.ping_response = { ok: bool }
              EOF

              lcn-common describe --interface:${metricsSourceCddl} --out:$out/gen $out/gen/mock_data_module.cddl
              logos-cpp-gen render $out/gen/mock_data_module.lcnbd --out:$out/gen
              logos-cpp-gen client $out/gen/mock_data_module.lcnbd --out:$out/gen

              lcn-common describe --interface:${metricsSourceCddl} --out:$out/gen $out/gen/mock_text_module.cddl
              logos-cpp-gen render $out/gen/mock_text_module.lcnbd --out:$out/gen

              lcn-common describe --out:$out/gen ${./tests/openmetrics_test_driver.cddl}
              logos-cpp-gen render $out/gen/openmetrics_test_driver.lcnbd --out:$out/gen

              python3 ${./tests/embed_test_schemas.py} \
                ${./openmetrics_module.cddl} \
                $out/gen/mock_data_module.cddl \
                ${metricsSourceCddl} \
                ${generated}/lcn_metrics_source.root \
                $out/gen/test_schemas.hpp

              python3 - "$out/gen/mock_data_module_types.h" "LOGOS_DOCUMENT_mockdata_ROOT" "$out/roots/mock_data.root" <<'PY'
              import re, sys
              text = open(sys.argv[1]).read()
              prefix = sys.argv[2]
              words = [re.search(rf"#define {prefix}_{i} 0x([0-9a-fA-F]+)ULL", text).group(1).zfill(16) for i in range(4)]
              open(sys.argv[3], "w").write("".join(words).lower())
              PY

              python3 - "$out/gen/mock_text_module_types.h" "LOGOS_DOCUMENT_mocktext_ROOT" "$out/roots/mock_text.root" <<'PY'
              import re, sys
              text = open(sys.argv[1]).read()
              prefix = sys.argv[2]
              words = [re.search(rf"#define {prefix}_{i} 0x([0-9a-fA-F]+)ULL", text).group(1).zfill(16) for i in range(4)]
              open(sys.argv[3], "w").write("".join(words).lower())
              PY

              lcn-common logos-runtime --out:$out/gen
              lcn-common logos-types --out:$out/gen

              mkdir -p rc_src rc_out
              logos-cpp-gen sources ${logos-sdk-common}/logos_sdk_common/contracts/logos_runtime_control.lcnbd --out:rc_src
              mapfile -t rc_args < rc_src/describe.args
              (cd rc_src && lcn-common describe --out:../rc_out "''${rc_args[@]}")
              cp rc_out/logos_runtime_control_types.h $out/gen/

              for m in mock_data_module mock_text_module openmetrics_test_driver; do
                cp "$out/gen/$m.map" "$out/lists/$m.map"
                cp "$out/gen/$m.exp" "$out/lists/$m.exports"
              done

              for m in openmetrics_module mock_data_module mock_text_module openmetrics_test_driver; do
                lcn-common static-table --out:$out/static/elf --module:$m "$out/lists/$m.map"
                lcn-common static-table --out:$out/static/macho --module:$m "$out/lists/$m.exports"
              done
            '';

          # 7c. Desktop direct_static contract check (same host executable and assertions as phones).
          desktopRuntime = logos-core-nim.packages.${system}.liblogos-runtime;
          staticFlavor = if isDarwin then "macho" else "elf";
          directStaticContract = stdenv.mkDerivation {
            name = "openmetrics-direct-static-contract";
            dontUnpack = true;
            nativeBuildInputs = [ pkgs.python3 ];
            buildPhase = ''
              set -eo pipefail
              mkdir -p obj work build
              ln -s ${mockProviders}/lib build/lib
              for cfile in ${mobileTestGen}/static/${staticFlavor}/*_static.c; do
                base=$(basename "$cfile" .c)
                cc -std=c11 -O2 -Wall -Werror \
                  -I${mobileTestGen}/gen -I${mobileTestGen}/static/${staticFlavor} \
                  -c "$cfile" -o "obj/$base.o"
              done
              c++ -std=c++20 -O2 -Wall -Wextra -Wpedantic -Werror -pthread \
                -I${logosSdkCpp}/include -I${mobileTestGen}/gen -I${mobileTestGen}/static/${staticFlavor} \
                -o openmetrics_mobile_host \
                ${./tests/openmetrics_mobile_host.cpp} \
                ${mobileTestGen}/gen/openmetrics_test_driver_module.cpp \
                obj/*_static.o \
                -L${desktopRuntime}/lib -llogos_runtime \
                -L${moduleLib}/lib -llogos_openmetrics_module \
                -L${mockProviders}/lib -lmock_data_module -lmock_text_module \
                -Wl,-rpath,${desktopRuntime}/lib \
                -Wl,-rpath,${moduleLib}/lib \
                -Wl,-rpath,${mockProviders}/lib

              python3 ${./tests/mobile_config.py} \
                --out app-config.cbor \
                --base "$PWD/work" \
                --openmetrics-root "$(cat ${generated}/openmetrics.root)" \
                --openmetrics-cfg-decl ${configDeclaration}/configuration-declaration.cbor \
                --mock-data-root "$(cat ${mobileTestGen}/roots/mock_data.root)" \
                --mock-text-root "$(cat ${mobileTestGen}/roots/mock_text.root)" \
                --metrics-source-root "$(cat ${generated}/lcn_metrics_source.root)"

              ./openmetrics_mobile_host app-config.cbor 2>&1 | tee report.txt
              grep -q '^OPENMETRICS_MOBILE_CONTRACT_OK$' report.txt
            '';
            installPhase = ''
              mkdir -p $out
              cp report.txt $out/
            '';
          };

          # 8. Phones (mobile plan M2.4): the module for Android and iOS through `mkLogosCppModule`'s
          #    `target`, libmicrohttpd cross-built from nixpkgs' source alongside.
          mobile = import ./nix/mobile.nix {
            inherit
              pkgs
              system
              generated
              configDeclaration
              mobileTestGen
              repoSrc
              mhdFeatureFlags
              logosSdkCpp
              ;
            src = ./.;
            mkLogosCppModule = logos-sdk-cpp.lib.mkLogosCppModule;
            mobileTargets = logos-sdk-cpp.lib.${system}.mobileTargets;
            logosSdkCommon = logos-sdk-common;
            logosCoreNim = logos-core-nim;
          };
        in
        {
          packages = {
            inherit openmetrics-module;
            default = openmetrics-module;
          } // mobile.packages;
          checks = {
            logos-module-check = moduleLib;
            lcn-conform = conformCheck;
            test-openmetrics-format = testOpenmetricsFormat;
            hosted-scrape-e2e = hostedScrapeE2e;
            direct-static-contract = directStaticContract;
          } // mobile.checks;
          inherit (mobile) apps;
          devShells.default = pkgs.mkShell {
            packages = [
              pkgs.cmake
              pkgs.python3
              pkgs.nlohmann_json
              libmicrohttpdStaticPic
              lcnCommon
              lcnConform
              logosSdkCpp
            ];
          };
        };

      bySystem = forAllSystems perSystem;
    in
    {
      packages = forAllSystems (s: bySystem.${s}.packages);
      checks = forAllSystems (s: bySystem.${s}.checks);
      apps = forAllSystems (s: bySystem.${s}.apps);
      devShells = forAllSystems (s: bySystem.${s}.devShells);
    };
}
