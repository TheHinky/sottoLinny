#!/bin/bash
set -euo pipefail

# macOS ships shasum; many Linux distributions (e.g. Fedora) only ship sha256sum.
sha256_of() {
    if command -v sha256sum >/dev/null; then sha256sum "$1"; else shasum -a 256 "$1"; fi
}

model_dir="${SOTTO_MODEL_DIR:-${MURMUR_MODEL_DIR:-$HOME/Library/Application Support/Murmur/Models}}"
model_name="parakeet-unified-en-0.6b-Q8_0.gguf"
model_sha="4b50b6dd862bf6e346929aaf4f5eaacec003bfa3f56462d6c874b41ef2f38795"
model_url="https://huggingface.co/handy-computer/parakeet-unified-en-0.6b-gguf/resolve/7e948f21b7bdbac698d3318db9d350f1096f3b6c/$model_name"
mkdir -p "$model_dir"

verify_model() {
    local actual_sha
    actual_sha=$(sha256_of "$1" | cut -d ' ' -f 1)
    [[ "$actual_sha" == "$model_sha" ]]
}

if [[ -f "$model_dir/$model_name" ]] && verify_model "$model_dir/$model_name"; then
    printf 'Verified model already installed: %s\n' "$model_dir/$model_name"
    exit 0
fi

printf 'Downloading Parakeet Unified English 0.6B (731 MB).\n'
curl --fail --location --retry 3 --connect-timeout 20 --continue-at - \
    --output "$model_dir/$model_name.download" "$model_url"
printf 'Verifying SHA-256…\n'
if ! verify_model "$model_dir/$model_name.download"; then
    rm -f "$model_dir/$model_name.download"
    printf 'Model integrity check failed; run this command again.\n' >&2
    exit 1
fi
mv -f "$model_dir/$model_name.download" "$model_dir/$model_name"
printf 'Ready: %s\n' "$model_dir/$model_name"
