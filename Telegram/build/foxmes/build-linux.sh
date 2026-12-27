#!/usr/bin/env bash
set -euo pipefail
if [ "${FOXMES_COLD_BUILD:-0}" = 1 ]; then
    export CCACHE_DISABLE=1
fi

script_dir="$(cd "$(dirname "$0")" && pwd)"
source_root="${FOXMES_SOURCE_ROOT:-$(cd "$script_dir/../../.." && pwd)}"
artifact_root="${FOXMES_ARTIFACT_ROOT:-$source_root/artifacts/linux}"
version="1.14.4"
linux_arch="${FOXMES_LINUX_ARCH:-$(uname -m)}"
case "$linux_arch" in
  x86_64|amd64)
    package_arch="x86_64"
    appimage_arch="x86_64"
    elf_machine="62"
    appimagetool_url="https://github.com/AppImage/appimagetool/releases/download/1.9.1/appimagetool-x86_64.AppImage"
    appimagetool_sha256="ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0"
    runtime_url="https://github.com/AppImage/type2-runtime/releases/download/20251108/runtime-x86_64"
    runtime_sha256="2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d"
    ;;
  aarch64|arm64)
    package_arch="arm64"
    appimage_arch="aarch64"
    elf_machine="183"
    appimagetool_url="https://github.com/AppImage/appimagetool/releases/download/1.9.1/appimagetool-aarch64.AppImage"
    appimagetool_sha256="f0837e7448a0c1e4e650a93bb3e85802546e60654ef287576f46c71c126a9158"
    runtime_url="https://github.com/AppImage/type2-runtime/releases/download/20251108/runtime-aarch64"
    runtime_sha256="00cbdfcf917cc6c0ff6d3347d59e0ca1f7f45a6df1a428a0d6d8a78664d87444"
    ;;
  *)
    echo "unsupported Linux architecture: $linux_arch" >&2
    exit 1
    ;;
esac
image_tag="foxmes:centos_env-$package_arch"
appdir="$source_root/out/FoxMes.AppDir"
tools="$source_root/out/foxmes-tools"

phase="${1:-all}"
case "$phase" in
  all|image|compile|package|prepare|shard|link) ;;
  *) echo "usage: $(basename "$0") [all|image|compile|package|prepare|shard|link]" >&2; exit 1 ;;
esac

prepare_image() {
  "$source_root/Telegram/patches/apply.sh"

  if [ "${FOXMES_REBUILD_IMAGE:-0}" != 1 ] && docker image inspect "$image_tag" >/dev/null 2>&1; then
    echo "using the $image_tag image already present here"
  elif [ "${FOXMES_REBUILD_IMAGE:-0}" != 1 ] && [ -n "${FOXMES_CENTOS_ENV_IMAGE:-}" ] && docker pull "$FOXMES_CENTOS_ENV_IMAGE"
  then
    echo "using the published image $FOXMES_CENTOS_ENV_IMAGE"
    docker tag "$FOXMES_CENTOS_ENV_IMAGE" "$image_tag"
  else
    if [ "${FOXMES_REQUIRE_PREPARED_IMAGE:-0}" = 1 ]; then
      echo "the prepared dependency image could not be loaded" >&2
      exit 1
    fi
    publish_after_build=
    if [ -n "${FOXMES_CENTOS_ENV_IMAGE:-}" ]; then
      echo "$FOXMES_CENTOS_ENV_IMAGE is not published yet, building it here" >&2
      publish_after_build=1
      if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
        {
          echo "### centos_env image built in this job"
          echo
          echo "\`$FOXMES_CENTOS_ENV_IMAGE\` was not published, so this run built"
          echo "it - about two hours - and pushed it. Later releases pull it in"
          echo "seconds until something under centos_env/ changes the tag again."
        } >> "$GITHUB_STEP_SUMMARY"
      fi
    fi
    export DEBUG=
    export LTO=
    FOXMES_DOCKER_NO_CACHE="${FOXMES_REBUILD_IMAGE:-0}" "$source_root/Telegram/build/prepare/linux.sh"
    docker tag tdesktop:centos_env "$image_tag"

    if [ -n "$publish_after_build" ]; then
      docker tag tdesktop:centos_env "$FOXMES_CENTOS_ENV_IMAGE"
      pushed=
      for attempt in 1 2 3; do
        if docker push "$FOXMES_CENTOS_ENV_IMAGE"; then
          pushed=1
          echo "published $FOXMES_CENTOS_ENV_IMAGE"
          break
        fi
        echo "push attempt $attempt failed" >&2
        [ "$attempt" = 3 ] || sleep 15
      done
      if [ -z "$pushed" ]; then
        if [ "${FOXMES_REQUIRE_IMAGE_PUBLISH:-0}" = 1 ]; then
          echo "could not publish the dependency image" >&2
          exit 1
        fi
        echo "could not push $FOXMES_CENTOS_ENV_IMAGE, continuing" >&2
        if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
          {
            echo "### centos_env image could not be published"
            echo
            echo "It was built here and the packages are fine, but the push to"
            echo "\`$FOXMES_CENTOS_ENV_IMAGE\` failed three times, so the next"
            echo "Linux run will build it again - about two hours."
          } >> "$GITHUB_STEP_SUMMARY"
        fi
      fi
    fi
  fi
}

compile_app() {
  local build_phase="${1:-compile}"
  local transfer_volumes=()
  if [ "$build_phase" = link ]; then
    transfer_volumes=(-v "${FOXMES_OBJECTS_DIR:?}:/var/foxmes-objects:ro")
  elif [ "$build_phase" = shard ]; then
    transfer_volumes=(-v "${FOXMES_PREPARED_OBJECTS_DIR:?}:/var/foxmes-prepared:ro")
  fi
  ccache_dir="${FOXMES_CCACHE_DIR:-$HOME/.cache/foxmes-ccache}"
  mkdir -p "$ccache_dir"
  ccache_tool=(docker run --rm -u "$(id -u):$(id -g)"
    -v "$ccache_dir:/var/cache/ccache" "$image_tag" ccache)
  if [ "${FOXMES_COLD_BUILD:-0}" != 1 ] && [ "$build_phase" != link ]; then
    "${ccache_tool[@]}" --zero-stats
  fi

  # The image sets CCACHE_DISABLE for its own dependency stages, and ccache
  # treats the variable as on whatever its value, so it is removed here.
  docker run --rm \
    --label "foxmes-build=${FOXMES_BUILD_ID:-local}" \
    -u "$(id -u):$(id -g)" \
    -v "$source_root:/usr/src/tdesktop" \
    -v "$ccache_dir:/var/cache/ccache" \
    -e CCACHE_MAXSIZE=5G \
    -e CCACHE_COMPILERCHECK=content \
    -e CCACHE_SLOPPINESS=pch_defines,time_macros,include_file_mtime,include_file_ctime \
    -e CONFIG=Release \
    -e FOXMES_COLD_BUILD="${FOXMES_COLD_BUILD:-0}" \
    -e FOXMES_DISTRIBUTED_PHASE="$build_phase" \
    -e FOXMES_SHARD_INDEX="${FOXMES_SHARD_INDEX:-0}" \
    -e FOXMES_BUILD_JOBS="${FOXMES_BUILD_JOBS:-2}" \
    -e FOXMES_CCACHE_DIR=/var/cache/ccache \
    -e FOXMES_DEPENDENCY_CONTEXT="${FOXMES_CENTOS_ENV_IMAGE:-local}" \
    -e FOXMES_BUILD_REVISION="${GITHUB_SHA:-$(git -C "$source_root" rev-parse HEAD)}" \
    ${transfer_volumes[@]+"${transfer_volumes[@]}"} \
    "$image_tag" \
    env -u CCACHE_DISABLE \
    /usr/src/tdesktop/Telegram/build/docker/centos_env/build.sh \
    -D CMAKE_CONFIGURATION_TYPES=Release \
    -D CMAKE_INSTALL_PREFIX=/usr \
    -D TDESKTOP_API_TEST=ON \
    -D DESKTOP_APP_DISABLE_AUTOUPDATE=ON \
    -D DESKTOP_APP_DISABLE_CRASH_REPORTS=ON \
    -D FOXMES_ALLOW_ENDPOINT_OVERRIDE=OFF
  if [ "${FOXMES_COLD_BUILD:-0}" != 1 ] && [ "$build_phase" != link ]; then
    "${ccache_tool[@]}" --show-stats
  fi
  if [ "$build_phase" = prepare ] || [ "$build_phase" = shard ]; then
    return
  fi

  rm -rf "$appdir"
  docker run --rm \
    -u "$(id -u):$(id -g)" \
    -v "$source_root:/usr/src/tdesktop" \
    -e DESTDIR=/usr/src/tdesktop/out/FoxMes.AppDir \
    "$image_tag" \
    cmake --install /usr/src/tdesktop/out --config Release --prefix /usr
}

verify_binary_arch() {
  local binary="$1" expected_machine="$2"
  python3 - "$binary" "$expected_machine" <<'PY'
import struct, sys
path, expected = sys.argv[1], int(sys.argv[2])
with open(path, "rb") as stream:
    header = stream.read(20)
if len(header) < 20 or header[:4] != b"\x7fELF":
    raise SystemExit(f"not an ELF binary: {path}")
if header[4] != 2 or header[5] != 1:
    raise SystemExit(f"expected 64-bit little-endian ELF binary: {path}")
machine = struct.unpack("<H", header[18:20])[0]
if machine != expected:
    raise SystemExit(f"expected ELF machine {expected}, got {machine}: {path}")
PY
}

package_app() {
  test -x "$appdir/usr/bin/FoxMes"
  verify_binary_arch "$appdir/usr/bin/FoxMes" "$elf_machine"
  rm -rf "$artifact_root"
  mkdir -p "$artifact_root" "$tools"
  ln -sfn usr/bin/FoxMes "$appdir/AppRun"
  cp "$appdir/usr/share/applications/ing.foxtail.FoxMes.desktop" "$appdir/ing.foxtail.FoxMes.desktop"
  cp "$appdir/usr/share/icons/hicolor/256x256/apps/ing.foxtail.FoxMes.png" "$appdir/ing.foxtail.FoxMes.png"

  tar -C "$appdir" -cJf "$artifact_root/FoxMes-$version-linux-$package_arch.tar.xz" .

  fetch_tool() {
    local url="$1" sha="$2" target="$3"
    if [ -f "$target" ] && echo "$sha  $target" | sha256sum --check --status --strict
    then
      echo "reusing $target"
      return
    fi
    curl --fail --location --proto '=https' --tlsv1.2 "$url" -o "$target"
    echo "$sha  $target" | sha256sum --check --strict
  }

  fetch_tool "$appimagetool_url" "$appimagetool_sha256" "$tools/appimagetool-$appimage_arch"
  fetch_tool "$runtime_url" "$runtime_sha256" "$tools/runtime-$appimage_arch"
  chmod +x "$tools/appimagetool-$appimage_arch"

  ARCH="$appimage_arch" "$tools/appimagetool-$appimage_arch" --appimage-extract-and-run \
    --runtime-file "$tools/runtime-$appimage_arch" \
    "$appdir" \
    "$artifact_root/FoxMes-$version-linux-$package_arch.AppImage"
}

case "$phase" in
  image)   prepare_image ;;
  compile) prepare_image; compile_app ;;
  prepare|shard|link) prepare_image; compile_app "$phase" ;;
  package) package_app ;;
  all)     prepare_image; compile_app; package_app ;;
esac
