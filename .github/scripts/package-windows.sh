#!/usr/bin/env bash
set -euo pipefail

binary=${1:?usage: package-windows.sh <built-bibilabo.exe>}
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
stage="$root/dist/bibilabo-win64"

rm -rf "$stage"
mkdir -p "$stage/lib/gstreamer-1.0"
cp "$binary" "$stage/bibilabo.exe"

windeployqt --release --no-translations --qmldir "$root/ui" "$stage/bibilabo.exe"

# Copy only GStreamer plugins that provide elements used by the client.
required_elements=(
    appsrc appsink queue decodebin audioconvert audioresample volume opusenc opusdec
    videorate videoconvert x264enc h264parse avdec_h264
    wasapi2src wasapi2sink d3d11screencapturesrc
)
for element in "${required_elements[@]}"; do
    details=$(gst-inspect-1.0 "$element")
    plugin_path=$(printf '%s\n' "$details" \
        | sed -nE 's/^[[:space:]]*Filename[[:space:]]*:?[[:space:]]+//p' \
        | head -n 1)
    if [[ -z "$plugin_path" ]]; then
        printf 'Cannot locate GStreamer plugin for element: %s\n' "$element" >&2
        exit 1
    fi
    plugin_path=$(cygpath -u "$plugin_path")
    cp -n "$plugin_path" "$stage/lib/gstreamer-1.0/"
done

scanner="$MINGW_PREFIX/libexec/gstreamer-1.0/gst-plugin-scanner.exe"
if [[ ! -f "$scanner" ]]; then
    printf 'Missing GStreamer plugin scanner: %s\n' "$scanner" >&2
    exit 1
fi
cp "$scanner" "$stage/gst-plugin-scanner.exe"

# Resolve recursive PE dependencies from the UCRT64 prefix into the app directory.
mingw_prefix_native=$(cygpath -m "$MINGW_PREFIX" | tr '[:upper:]' '[:lower:]')
copy_prefix_dependencies() {
    local binary_path=$1 output line dependency library dependency_native unix_path
    output=$(ntldd -R "$binary_path")
    while IFS= read -r line; do
        [[ "$line" == *' => '* ]] || continue
        dependency=${line#* => }
        dependency=${dependency% \(*}
        if [[ "$dependency" == 'not found' ]]; then
            library=${line%% => *}
            library=$(printf '%s\n' "$library" | sed 's/^[[:space:]]*//;s/[[:space:]]*$//')
            library=${library,,}
            case "$library" in
                api-ms-*.dll|ext-ms-*.dll) continue ;;
            esac
            printf 'Unresolved DLL dependency of %s: %s\n' "$binary_path" "$line" >&2
            return 1
        fi
        unix_path=$(cygpath -u "$dependency")
        dependency_native=$(cygpath -m "$dependency" | tr '[:upper:]' '[:lower:]')
        if [[ -f "$unix_path" && "$dependency_native" == "$mingw_prefix_native/"* ]]; then
            cp -n "$unix_path" "$stage/"
        fi
    done <<< "$output"
}

for file in "$stage/bibilabo.exe" "$stage/gst-plugin-scanner.exe" \
    "$stage"/lib/gstreamer-1.0/*.dll; do
    copy_prefix_dependencies "$file"
done

# Use synthetic sidecar credentials only for smoke testing; never upload them.
cat > "$stage/B.env" <<'EOF'
export BIBILABO_HOST='127.0.0.1'
export BIBILABO_PORT='1'
export BIBILABO_SIDE='B'
export BIBILABO_TOKEN='0000000000000000000000000000000000000000000000000000000000000000'
export BIBILABO_KEY='0000000000000000000000000000000000000000000000000000000000000000'
EOF

# Keep the app's PATH free of MSYS2/Qt/GStreamer development installs.
registry_path=$(cygpath -w "$stage/gst-registry-smoke.bin")
env_binary=$(command -v env)
PATH="$stage:/c/Windows/System32" \
GST_REGISTRY="$registry_path" \
QT_QUICK_BACKEND=software \
"$env_binary" -u GST_PLUGIN_PATH -u GST_PLUGIN_PATH_1_0 \
    -u GST_PLUGIN_SYSTEM_PATH -u GST_PLUGIN_SYSTEM_PATH_1_0 \
    -u GST_PLUGIN_SCANNER -u QT_PLUGIN_PATH -u QML_IMPORT_PATH -u QML2_IMPORT_PATH \
    -u QT_QPA_PLATFORM_PLUGIN_PATH \
    "$stage/bibilabo.exe" --smoke-test

rm -f "$stage/B.env" "$stage/gst-registry-smoke.bin"*
if find "$stage" -type f -iname '*.env' -print -quit | grep -q .; then
    printf 'Refusing to package an environment configuration file.\n' >&2
    exit 1
fi
