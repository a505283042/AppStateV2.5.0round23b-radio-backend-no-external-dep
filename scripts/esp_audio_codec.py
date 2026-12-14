Import("env")

import os

project_dir = env.subst("$PROJECT_DIR")
codec_root = os.path.join(project_dir, "lib", "esp-adf-libs", "esp_audio_codec")
codec_include = os.path.join(codec_root, "include")
target_lib = os.path.join(codec_root, "lib", "esp32s3")

if not os.path.isdir(target_lib):
    raise RuntimeError(
        "ESP Audio Codec submodule is missing. Run: "
        "git submodule update --init --recursive"
    )

env.Append(CPPPATH=[
    codec_include,
    os.path.join(codec_include, "decoder"),
    os.path.join(codec_include, "decoder", "impl"),
    os.path.join(codec_include, "simple_dec"),
    os.path.join(codec_include, "simple_dec", "impl"),
])

env.Append(LIBPATH=[target_lib])
# TS demuxer lives in esp_audio_simple_dec; AAC decoder lives in esp_audio_codec.
env.Append(LIBS=["esp_audio_simple_dec", "esp_audio_codec"])

print("[ESP Audio Codec] ESP32-S3 AAC + MPEG-TS decoder libraries enabled")
