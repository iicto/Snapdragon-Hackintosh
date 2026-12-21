#!/usr/bin/env bash
# 编译并签名 Yoga Slim 7x 合体版 CoreAudio HAL 驱动（4 通道分频 DSP 输出 + RNNoise AI 降噪麦输入）
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../../.." && pwd)"
AUDIO_DIR="$ROOT/tools/stage1-kc/native-audio"
HAL_DIR="$AUDIO_DIR/hal"
RN_DIR="$HAL_DIR/third_party/rnnoise"
OUT_DIR="$ROOT/build/stage5-audio"
RN_SRCS=(denoise rnn rnn_data pitch kiss_fft celt_lpc)

# 支持 --local 在本机 macOS（主力 Mac 或 Yoga macOS）直接编译、签名与门禁校验
if [[ "${1:-}" == "--local" ]]; then
  OBJ_DIR="$OUT_DIR/obj-local"
  DRV="$OUT_DIR/X1EAudio.driver"
  rm -rf "$OBJ_DIR" "$DRV"
  mkdir -p "$OBJ_DIR" "$DRV/Contents/MacOS"
  cp "$HAL_DIR/Info.plist" "$DRV/Contents/Info.plist"

  ARCH_FLAGS=(-arch arm64e -arch arm64 -mmacosx-version-min=14.0)
  for f in "${RN_SRCS[@]}"; do
    clang "${ARCH_FLAGS[@]}" -std=c11 -O2 -w -DNDEBUG \
      -I "$RN_DIR/include" -I "$RN_DIR/src" \
      -c "$RN_DIR/src/$f.c" -o "$OBJ_DIR/rn-$f.o"
  done
  clang "${ARCH_FLAGS[@]}" -std=c11 -O2 -Wall -Wextra -Werror \
    -I "$AUDIO_DIR" -I "$HAL_DIR" -I "$RN_DIR/include" \
    -c "$HAL_DIR/X1EAudioDsp.c" -o "$OBJ_DIR/X1EAudioDsp.o"
  clang "${ARCH_FLAGS[@]}" -std=c11 -O2 -Wall -Wextra -Werror \
    -I "$AUDIO_DIR" -I "$HAL_DIR" -I "$RN_DIR/include" \
    -c "$HAL_DIR/X1EMicNsCore.c" -o "$OBJ_DIR/X1EMicNsCore.o"
  clang "${ARCH_FLAGS[@]}" -std=c11 -O2 -Wall -Wextra -Werror \
    -I "$AUDIO_DIR" -I "$HAL_DIR" -I "$RN_DIR/include" \
    -c "$HAL_DIR/X1EAudioPlugIn.c" -o "$OBJ_DIR/X1EAudioPlugIn.o"

  clang "${ARCH_FLAGS[@]}" -bundle \
    "$OBJ_DIR/X1EAudioPlugIn.o" "$OBJ_DIR/X1EAudioDsp.o" "$OBJ_DIR/X1EMicNsCore.o" "$OBJ_DIR"/rn-*.o \
    -framework CoreAudio -framework CoreFoundation -framework IOKit -lm \
    -Wl,-exported_symbol,_X1EAudio_Create \
    -o "$DRV/Contents/MacOS/X1EAudio"

  plutil -lint "$DRV/Contents/Info.plist" >/dev/null
  codesign --force --sign - --timestamp=none "$DRV"
  codesign --verify --strict "$DRV"
  file "$DRV/Contents/MacOS/X1EAudio"
  nm -g "$DRV/Contents/MacOS/X1EAudio" | grep -q ' T _X1EAudio_Create$'
  codesign -dvvv "$DRV" 2>&1 | head -n 6
  echo "Built (local, 4ch-DSP + RNNoise): $DRV"
  exit 0
fi

MAC_HOST="${MAC_HOST:-mac-builder}"
REMOTE_DIR="~/x1e-audio-hal"

mkdir -p "$OUT_DIR"
ssh -o BatchMode=yes "$MAC_HOST" "mkdir -p $REMOTE_DIR/hal/third_party"
scp -q "$AUDIO_DIR/X1EAudioAbi.h" "$MAC_HOST:$REMOTE_DIR/"
scp -q "$HAL_DIR/X1EAudioPlugIn.c" \
       "$HAL_DIR/X1EAudioDsp.h" \
       "$HAL_DIR/X1EAudioDsp.c" \
       "$HAL_DIR/X1EMicNsCore.h" \
       "$HAL_DIR/X1EMicNsCore.c" \
       "$HAL_DIR/Info.plist" \
       "$MAC_HOST:$REMOTE_DIR/hal/"
scp -rq "$RN_DIR" "$MAC_HOST:$REMOTE_DIR/hal/third_party/"

ssh -o BatchMode=yes "$MAC_HOST" "bash -euo pipefail -c '
cd $REMOTE_DIR
rm -rf obj X1EAudio.driver
mkdir -p obj X1EAudio.driver/Contents/MacOS
cp hal/Info.plist X1EAudio.driver/Contents/Info.plist
for f in denoise rnn rnn_data pitch kiss_fft celt_lpc; do
  clang -arch arm64e -arch arm64 -mmacosx-version-min=14.0 -std=c11 -O2 -w -DNDEBUG \
    -I hal/third_party/rnnoise/include -I hal/third_party/rnnoise/src \
    -c hal/third_party/rnnoise/src/\$f.c -o obj/rn-\$f.o
done
for src in X1EAudioDsp X1EMicNsCore X1EAudioPlugIn; do
  clang -arch arm64e -arch arm64 -mmacosx-version-min=14.0 -std=c11 -O2 -Wall -Wextra -Werror \
    -I . -I hal -I hal/third_party/rnnoise/include \
    -c hal/\$src.c -o obj/\$src.o
done
clang -arch arm64e -arch arm64 -mmacosx-version-min=14.0 -bundle \
  obj/X1EAudioPlugIn.o obj/X1EAudioDsp.o obj/X1EMicNsCore.o obj/rn-*.o \
  -framework CoreAudio -framework CoreFoundation -framework IOKit -lm \
  -Wl,-exported_symbol,_X1EAudio_Create \
  -o X1EAudio.driver/Contents/MacOS/X1EAudio
codesign --force --sign - --timestamp=none X1EAudio.driver
codesign --verify --strict X1EAudio.driver
file X1EAudio.driver/Contents/MacOS/X1EAudio
codesign -dvvv X1EAudio.driver 2>&1 | head -n 6
'"

rm -rf "$OUT_DIR/X1EAudio.driver"
scp -rq "$MAC_HOST:$REMOTE_DIR/X1EAudio.driver" "$OUT_DIR/X1EAudio.driver"
echo "Built (4ch-DSP + RNNoise): $OUT_DIR/X1EAudio.driver"
