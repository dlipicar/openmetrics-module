# The body of `nix run .#test-openmetrics-android` (nix/mobile.nix sets sdk, bundle, and
# systemImage). Boots a headless API 35 x86_64 emulator with its own adb server (needs /dev/kvm),
# pushes the phone runtime, openmetrics_module, both C++ mock metrics_source providers,
# openmetrics_mobile_host, test_openmetrics_format, and app-config.cbor to /data/local/tmp, runs
# both executables, verifies exit codes and explicit markers, writes DIR/transcript.txt, and
# stops the emulator.
#
# Usage: test-openmetrics-android [DIR]

out=${1:-build/openmetrics-android-test}
mkdir -p "$out"
out=$(cd "$out" && pwd)
if [ ! -r /dev/kvm ] || [ ! -w /dev/kvm ]; then
  echo "test-openmetrics-android: /dev/kvm is not usable by $(id -un)" >&2
  exit 1
fi

work=$(mktemp -d "${TMPDIR:-/tmp}/lcn-om-android-XXXXXX")
export ANDROID_SDK_ROOT="$sdk/libexec/android-sdk"
export ANDROID_HOME="$ANDROID_SDK_ROOT"
export ANDROID_USER_HOME="$work/user"
export ANDROID_AVD_HOME="$work/avd"
mkdir "$ANDROID_USER_HOME" "$ANDROID_AVD_HOME"

bare() {
  local fd
  for fd in "/proc/$BASHPID/fd"/*; do
    fd=${fd##*/}
    if [ "$fd" -gt 2 ]; then
      exec {fd}>&-
    fi
  done
  exec "$@"
}
adb() {
  (bare timeout --foreground -k 10 "$1" "$ANDROID_SDK_ROOT/platform-tools/adb" "${@:2}") </dev/null
}
unused() {
  ! (exec 3<>"/dev/tcp/127.0.0.1/$1") 2>/dev/null
}

export ADB_LOCAL_TRANSPORT_MAX_PORT=5554
for port in $(shuf -i 20000-29999 -n 20); do
  if unused "$port"; then
    export ANDROID_ADB_SERVER_PORT="$port"
    break
  fi
done

emulator=""
stop() {
  if [ -n "$emulator" ]; then
    adb 20 emu kill >/dev/null 2>&1 || true
    for _ in $(seq 1 20); do
      kill -0 "$emulator" 2>/dev/null || break
      sleep 1
    done
    kill -9 "$emulator" 2>/dev/null || true
    wait "$emulator" 2>/dev/null || true
  fi
  adb 20 kill-server >/dev/null 2>&1 || true
  cp "$work/emulator.log" "$out/emulator.log" 2>/dev/null || true
  rm -rf "$work"
}
trap stop EXIT

adb 60 start-server >"$work/adb.log" 2>&1 || {
  cat "$work/adb.log" >&2
  exit 1
}

for half in $(shuf -i 2793-2840); do
  port=$((2 * half))
  if unused "$port" && unused "$((port + 1))"; then
    break
  fi
done
export ANDROID_SERIAL="emulator-$port"
echo no | "$sdk/bin/avdmanager" create avd --force -n lcn-om -k "$systemImage" \
  -p "$ANDROID_AVD_HOME/lcn-om.avd" >/dev/null
echo "test-openmetrics-android: booting $systemImage on $ANDROID_SERIAL" >&2
bare "$ANDROID_SDK_ROOT/emulator/emulator" -avd lcn-om -port "$port" -memory 4096 -no-window \
  -no-audio -no-boot-anim -no-snapshot -gpu swiftshader_indirect -accel on \
  </dev/null >"$work/emulator.log" 2>&1 &
emulator=$!
end=$((SECONDS + 300))
until [ "$(adb 20 shell getprop sys.boot_completed 2>/dev/null | tr -d '\r')" = 1 ]; do
  if ! kill -0 "$emulator" 2>/dev/null || [ "$SECONDS" -gt "$end" ]; then
    echo "test-openmetrics-android: $ANDROID_SERIAL did not boot; tail of log:" >&2
    tail -20 "$work/emulator.log" >&2
    exit 1
  fi
  sleep 2
done
echo "test-openmetrics-android: booted" >&2

dest=/data/local/tmp/lcn-openmetrics-m24
on_device() {
  adb "$1" shell "$2; echo LCN_EXIT=\$?" 2>&1 | tr -d '\r'
}
status_of() { sed -n 's/^LCN_EXIT=\([0-9]*\)$/\1/p' | tail -1; }

run() {
  echo "== the device"
  echo "Android $(adb 20 shell getprop ro.build.version.release | tr -d '\r'), API $(adb 20 shell getprop ro.build.version.sdk | tr -d '\r'), ABI $(adb 20 shell getprop ro.product.cpu.abi | tr -d '\r'), SELinux $(adb 20 shell getenforce | tr -d '\r')"
  adb 20 shell uname -a | tr -d '\r'

  echo "== push binaries and libraries to $dest"
  adb 60 shell "rm -rf $dest && mkdir -p $dest/run"
  adb 300 push "$bundle/lib/." "$bundle/bin/." "$bundle/app-config.cbor" "$dest/" >/dev/null
  adb 60 shell chmod 755 "$dest/test_openmetrics_format" "$dest/openmetrics_mobile_host"

  echo "== 1. test_openmetrics_format"
  on_device 120 "cd $dest && ./test_openmetrics_format" | tee "$work/format.txt"

  echo "== 2. openmetrics_mobile_host"
  on_device 300 "cd $dest && ./openmetrics_mobile_host app-config.cbor" | tee "$work/contract.txt"

  fmt_rc=$(status_of <"$work/format.txt")
  ctl_rc=$(status_of <"$work/contract.txt")
  echo "== summary"
  echo "test_openmetrics_format exit: ${fmt_rc:-(none)}"
  echo "openmetrics_mobile_host exit: ${ctl_rc:-(none)}"
  if [ "$fmt_rc" = 0 ] && [ "$ctl_rc" = 0 ] &&
     grep -q '^OPENMETRICS_MOBILE_CONTRACT_OK$' "$work/contract.txt" &&
     grep -qE '^Summary: [1-9][0-9]* passed, 0 failed$' "$work/format.txt"; then
    echo "OPENMETRICS_ANDROID_OK"
  fi
}

run 2>&1 | tee "$out/transcript.txt"
grep -q '^OPENMETRICS_ANDROID_OK$' "$out/transcript.txt"
