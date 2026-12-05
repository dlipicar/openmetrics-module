# The body of `nix run .#test-openmetrics-ios` (nix/mobile.nix sets kit, buildRuntime,
# buildOpenmetricsSim, buildMockDataSim, buildMockTextSim, sdkcpp, nlohmannInc, repoSrc,
# moduleSrc). Needs Xcode with an iOS simulator runtime; DEVELOPER_DIR is unset inside.
#
# 1. Builds core's LogosRuntime.framework (simulator), openmetrics_module.framework,
#    mock_data_module.framework, and mock_text_module.framework (each via mkLogosCppModule
#    and audited with mobile-audit).
# 2. Compiles test_openmetrics_format and openmetrics_mobile_host for arm64-apple-ios15.0-simulator
#    linking the four frameworks (direct_static via lcn-common static-table, no dlopen/dlsym).
# 3. Creates a throwaway simulator from the newest iOS runtime, runs both executables with
#    `simctl spawn`, checks exit codes and explicit markers, deletes the simulator in EXIT trap.
#
# Usage: test-openmetrics-ios [DIR]

out=${1:-build/openmetrics-ios-test}
mkdir -p "$out"
out=$(cd "$out" && pwd)
minIos=15.0
target=arm64-apple-ios$minIos-simulator

unset DEVELOPER_DIR SDKROOT MACOSX_DEPLOYMENT_TARGET IPHONEOS_DEPLOYMENT_TARGET
xcrun=/usr/bin/xcrun
if ! simSdk=$("$xcrun" --sdk iphonesimulator --show-sdk-path 2>/dev/null) ||
   ! clang=$("$xcrun" --sdk iphonesimulator -f clang 2>/dev/null); then
  echo "test-openmetrics-ios: no iOS simulator SDK; install Xcode and select it with xcode-select" >&2
  exit 1
fi
toolchain=$(dirname "$clang")
CXX="$toolchain/clang++"
CC="$toolchain/clang"
nm_() { "$xcrun" nm "$@"; }

work=$(mktemp -d "${TMPDIR:-/tmp}/lcn-om-ios-XXXXXX")
cleanup() {
  local udid=""
  [ ! -s "$work/udid" ] || udid=$(cat "$work/udid")
  if [ -n "$udid" ]; then
    "$xcrun" simctl shutdown "$udid" >/dev/null 2>&1 || true
    "$xcrun" simctl delete "$udid" >/dev/null 2>&1 || true
  fi
  rm -rf "$work"
}
trap cleanup EXIT

run() {
  echo "== 1. build simulator frameworks"
  "$buildRuntime" "$out/runtime"
  "$buildOpenmetricsSim" "$out/om-sim"
  "$buildMockDataSim" "$out/mock-data-sim"
  "$buildMockTextSim" "$out/mock-text-sim"

  app=$out/app
  rm -rf "$app"
  mkdir -p "$app"
  cp -R "$out/runtime/iphonesimulator/LogosRuntime.framework" "$app/"
  cp -R "$out/om-sim/logos_openmetrics_module.framework" "$app/"
  cp -R "$out/mock-data-sim/mock_data_module.framework" "$app/"
  cp -R "$out/mock-text-sim/mock_text_module.framework" "$app/"

  echo "== 2. compile test_openmetrics_format and openmetrics_mobile_host for $target"
  "$CXX" -target "$target" -isysroot "$simSdk" -std=c++20 -O2 -Wall -Wextra \
    -I"$moduleSrc/include" -I"$moduleSrc/tests" -I"$repoSrc/src" -I"$nlohmannInc" \
    -o "$app/test_openmetrics_format" \
    "$moduleSrc/tests/test_format_main.cpp" \
    "$repoSrc/src/openmetrics_format.cpp" \
    "$repoSrc/tests/test_openmetrics_format.cpp" \
    "$moduleSrc/tests/test_metrics_checks.cpp"

  # Compile static tables as C11 objects, then link with C++20 host + driver module.
  mkdir -p "$work/obj"
  for cfile in "$kit"/gen/*_static.c; do
    base=$(basename "$cfile" .c)
    "$CC" -target "$target" -isysroot "$simSdk" -std=c11 -O2 -Wall -Werror \
      -I"$kit/gen" -c "$cfile" -o "$work/obj/$base.o"
  done
  "$CXX" -target "$target" -isysroot "$simSdk" -std=c++20 -O2 -Wall -Wextra -Wpedantic -Werror \
    -I"$sdkcpp/include" -I"$kit/gen" \
    -o "$app/openmetrics_mobile_host" \
    "$moduleSrc/tests/openmetrics_mobile_host.cpp" \
    "$kit/gen/openmetrics_test_driver_module.cpp" \
    "$work"/obj/*_static.o \
    -F"$app" \
    -framework LogosRuntime \
    -framework logos_openmetrics_module \
    -framework mock_data_module \
    -framework mock_text_module \
    -Wl,-rpath,@executable_path

  echo "host links:"
  "$xcrun" otool -L "$app/openmetrics_mobile_host" | tail -n +2 | sed 's/^\t*/  /'
  echo "host undefined dlopen/dlsym/dlvsym (none expected):"
  if nm_ -u "$app/openmetrics_mobile_host" | grep -wE '_dlopen|_dlsym|_dlvsym'; then
    echo "FAIL: host references dlopen/dlsym"
    return 1
  fi
  echo "  none"

  echo "== 3. create and boot throwaway iOS simulator"
  local runtimes runtime device udid fmt_rc=0 ctl_rc=0
  runtimes=$("$xcrun" simctl list runtimes -j)
  runtime=$(jq -r '[.runtimes[] | select(.isAvailable and (.identifier | test("SimRuntime\\.iOS-[0-9]+-[0-9]+$")))]
    | sort_by(.version | split(".") | map(tonumber)) | last | .identifier // empty' <<<"$runtimes")
  if [ -z "$runtime" ]; then
    echo "test-openmetrics-ios: no iOS simulator runtime installed"
    return 1
  fi
  device=$(jq -r --arg r "$runtime" '.runtimes[] | select(.identifier == $r)
    | [.supportedDeviceTypes[] | select(.productFamily == "iPhone")] | first | .identifier // empty' <<<"$runtimes")
  udid=$("$xcrun" simctl create "lcn-m24-openmetrics-$$" "$device" "$runtime")
  echo "$udid" >"$work/udid"
  echo "booting $device on $runtime ($udid)"
  "$xcrun" simctl boot "$udid"
  if ! timeout 300 "$xcrun" simctl bootstatus "$udid" -b >/dev/null; then
    echo "simulator did not report booted within 300 s; running anyway"
  fi

  rm -rf "$out/run"
  mkdir -p "$out/run"
  python3 "$moduleSrc/tests/mobile_config.py" \
    --out "$app/app-config.cbor" \
    --base "$out/run" \
    --openmetrics-root "$(cat "$kit/roots/openmetrics.root")" \
    --openmetrics-cfg-decl "$kit/configuration-declaration.cbor" \
    --mock-data-root "$(cat "$kit/roots/mock_data.root")" \
    --mock-text-root "$(cat "$kit/roots/mock_text.root")" \
    --metrics-source-root "$(cat "$kit/roots/lcn_metrics_source.root")"

  echo "== 4. test_openmetrics_format in simulator"
  "$xcrun" simctl spawn "$udid" "$app/test_openmetrics_format" </dev/null | tee "$work/format.txt" || fmt_rc=$?
  echo "test_openmetrics_format exit: $fmt_rc"

  echo "== 5. openmetrics_mobile_host in simulator"
  "$xcrun" simctl spawn "$udid" "$app/openmetrics_mobile_host" "$app/app-config.cbor" </dev/null | tee "$work/contract.txt" || ctl_rc=$?
  echo "openmetrics_mobile_host exit: $ctl_rc"

  if [ "$fmt_rc" = 0 ] && [ "$ctl_rc" = 0 ] &&
     grep -q '^OPENMETRICS_MOBILE_CONTRACT_OK$' "$work/contract.txt" &&
     grep -qE '^Summary: [1-9][0-9]* passed, 0 failed$' "$work/format.txt"; then
    echo "OPENMETRICS_IOS_OK"
  fi
}

run 2>&1 | tee "$out/transcript.txt"
grep -q '^OPENMETRICS_IOS_OK$' "$out/transcript.txt"
