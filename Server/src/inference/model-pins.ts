import { basename } from "node:path";

/** Immutable identities for pinned speech and text models. */
export const parakeetUnifiedEnPin = {
  bytes: 731_357_568,
  sha256: "4b50b6dd862bf6e346929aaf4f5eaacec003bfa3f56462d6c874b41ef2f38795",
};

export const whisperLargeV3TurboPin = {
  bytes: 1_624_555_275,
  sha256: "1fc70f774d38eb169993ac391eea357ef47c88757ef72ee5943879b7e8e2bc69",
};

export const speechModelPin = parakeetUnifiedEnPin;

export function resolveSpeechModelSpec(modelPath: string) {
  if (basename(modelPath) === "ggml-large-v3-turbo.bin") {
    return {
      id: "whisper-large-v3-turbo",
      pin: whisperLargeV3TurboPin,
    };
  }
  return {
    id: "parakeet-unified-en-0.6b",
    pin: parakeetUnifiedEnPin,
  };
}

export const linuxProofModelPin = {
  bytes: 2_497_281_120,
  sha256: "3605803b982cb64aead44f6c1b2ae36e3acdb41d8e46c8a94c6533bc4c67e597",
};

// The MLX helper verifies its six-file artifact before emitting `ready`.
export const macProofManifestSHA256 =
  "6689706a7d1a746920df5c5d5dc1e8ed3280790a542085d6e3c870c565e77307";
