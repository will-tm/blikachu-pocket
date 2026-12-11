#!/bin/sh
# The CI firmware build, run in the build image (utils/ci/Dockerfile) from the
# repository root: the west workspace at its pinned revisions, every patched
# dependency back to its upstream tree, firmware/build.sh mcuboot, the
# LittleFS publication test, and the artifacts in firmware/out.
set -eu

cd firmware
python3 -m venv .venv
. .venv/bin/activate
pip install --quiet -r requirements.txt requests jsonschema   # west blobs fetch needs the last two

mkdir -p .west
printf '[manifest]\npath = .\nfile = west.yml\n\n[zephyr]\nbase = deps/zephyr\n' > .west/config
# Only the board's and the IMU's HALs; nrf_hw_models depends on a filtered one.
west config manifest.project-filter -- "-hal_.*,-nrf_hw_models,+hal_bouffalolab,+hal_st"
west update --narrow -o=--depth=1

# A cached workspace holds these checkouts as an earlier patch stack left
# them, and build.sh can only unwind the current stack: start every patched
# dependency from its pinned upstream tree (patches also add files).
for d in deps/zephyr deps/bootloader/mcuboot deps/modules/lib/hostap \
         deps/retro-go deps/libretro/common deps/libretro/gambatte \
         deps/libretro/snes9x2005 deps/libretro/gpsp; do
    if [ -d "$d/.git" ]; then
        git -C "$d" reset -q --hard
        git -C "$d" clean -fdq
    fi
done

./build.sh mcuboot

cc -std=c11 -O2 '-D__maybe_unused=__attribute__((unused))' \
    -DLFS_NO_DEBUG -DLFS_NO_WARN -DLFS_NO_ERROR \
    -Ideps/modules/fs/littlefs tests/littlefs_publication.c \
    deps/modules/fs/littlefs/lfs.c deps/modules/fs/littlefs/lfs_util.c \
    -o build/littlefs_publication
build/littlefs_publication

name=blikachu-pocket-$(git describe --tags --always)
rm -rf out
mkdir -p out
cp build/firmware/zephyr/zephyr.signed.bin out/firmware.bin
cp build/firmware.uf2 build/factory-pikachu.bin build/factory-hello-kitty.bin out/
for ext in elf map; do
    cp "build/firmware/zephyr/zephyr.$ext" "out/$name.$ext"
done
ls -l out
