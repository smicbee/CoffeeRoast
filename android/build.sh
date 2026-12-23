#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
export ANDROID_HOME="${ANDROID_HOME:-$HOME/.local/share/android-sdk}"
if [[ -z "${JAVA_HOME:-}" && -x "$HOME/.local/share/jdks/temurin-17/bin/javac" ]]; then
  export JAVA_HOME="$HOME/.local/share/jdks/temurin-17"
fi
[[ -x "${JAVA_HOME:-}/bin/javac" ]] || { echo "JDK 17 with javac required (set JAVA_HOME)" >&2; exit 2; }
[[ -f "$ANDROID_HOME/platforms/android-36/android.jar" ]] || { echo "Android SDK platform 36 missing under $ANDROID_HOME" >&2; exit 2; }
cd "$ROOT"
./gradlew testDebugUnitTest lintDebug assembleDebug assembleRelease --no-daemon
