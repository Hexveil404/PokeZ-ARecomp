#!/bin/bash
# ZA Recomp release for Windows: build/dist-za/ZA Recomp/ (ZIP=1: + ZA-Recomp-windows.zip). No game code or game files:
# the start screen reads the player's own .xci / .nsp with their prod.keys (zaimport/) and recompiles the game on their
# machine (lasgen/ = tools/gen.py frozen by PyInstaller, zig/ = the compiler, gamelib-src/ = the headers it includes).
# Run from Git Bash with MSYS2 (UCRT64) installed, Python 3.12 (py launcher) and the .NET 8 SDK. Downloads once: zig
# (ziglang.org, hash checked), the generator's Python packages (PyPI), LibHac (NuGet).
# FFmpeg: the LGPL build from tools/build_deps_windows.sh (build/deps-win, made here once; MSYS2's is GPL).
set -euo pipefail
cd "$(dirname "$0")/../.."
export PATH="/c/msys64/ucrt64/bin:/c/msys64/usr/bin:$PATH"
# (the game code's flags: part of the library id. zig cc compiles -O1, -O2 and -O3 alike at clang's -O2; -Xclang -O3 is
# its real -O3: 2.4% more fps in Pokémon Z-A's city on two cores, in the same compile time)
GENOPT="-O2 -Xclang -O3 -DGUEST_VOLATILE" GENARCH=-march=x86-64-v3
B=build/za-dist D="build/dist-za/ZA Recomp"

# 1. the compiler (Windows' curl: MSYS2's one rejects TLS-inspecting proxies' certificates)
ZIP_ZIG=build/zig-dl/zig-x86_64-windows-0.17.0.zip
if [ ! -x build/zig/zig.exe ]; then
    mkdir -p build/zig-dl
    [ -f $ZIP_ZIG ] || /c/Windows/System32/curl.exe -fsSL -o $ZIP_ZIG https://ziglang.org/download/0.17.0/zig-x86_64-windows-0.17.0.zip
    bash tools/fetch_zig.sh
fi
# 2. the generator helper (its own venv: only what gen.py needs, not the randomizer's packages)
if [ ! -f build/gen-venv/.ok ]; then
    py -3.12 -m venv build/gen-venv
    build/gen-venv/Scripts/python.exe -m pip install -q capstone==5.0.9 unicorn==2.1.4 lz4==4.4.5 pyinstaller==6.22.3
    touch build/gen-venv/.ok
fi
USERPROFILE="$(cygpath -w ~)" build/gen-venv/Scripts/python.exe -m PyInstaller --noconfirm --clean --log-level WARN \
    --distpath build/helper --workpath build/pyinstaller tools/lasgen.spec
build/gen-venv/Scripts/python.exe tools/pe_no_cfg.py build/helper/lasgen/lasgen.exe
# 2b. the button icons + opt-in battle layout preparer (zaprompts + ooz; all resources come from the player's game)
mkdir -p build/ooz
(cd third_party/ooz && g++ -O2 -shared -static -include sys/stat.h -Dmain=ooz_main kraken.cpp bitknit.cpp lzna.cpp \
    ooz_lib.cpp -o ../../build/ooz/ooz.dll -Wl,-u,__mingw_fe_dfl_env)  # (-u: newer MinGW libmingwex needs CRT_fp10 from libmingw32)
# oodec: the same decoder as its own program, which the runtime runs on a block the game fails to decode (#248);
# ooz's own main renamed away, oodec.cpp's kept (runtime/services/fs.c oodle_native)
(cd third_party/ooz && g++ -O2 -include sys/stat.h -Dmain=ooz_main -c kraken.cpp -o ../../build/ooz/kraken.o &&
    g++ -O2 -include sys/stat.h -c bitknit.cpp -o ../../build/ooz/bitknit.o && g++ -O2 -include sys/stat.h -c lzna.cpp \
    -o ../../build/ooz/lzna.o && g++ -O2 -include sys/stat.h -c oodec.cpp -o ../../build/ooz/oodec.o &&
    cd ../../build/ooz && g++ -static kraken.o bitknit.o lzna.o oodec.o -o oodec.exe -Wl,-u,__mingw_fe_dfl_env)
mkdir -p build/hd  # (the HD texture pack's helper, --hdpack)
gcc -O2 -shared -static -o build/hd/hd_native.dll tools/za/hd_native.c
if [ ! -f build/prompts-venv/.ok2 ]; then  # (.ok2: texture2ddecoder, the team icons' BC7)
    py -3.12 -m venv build/prompts-venv
    build/prompts-venv/Scripts/python.exe -m pip install -q pillow==13.0.0 numpy==2.5.4 fonttools==4.67.0 cffsubr==0.4.0 texture2ddecoder==1.0.6 \
        pyinstaller==6.22.3
    touch build/prompts-venv/.ok2
fi
USERPROFILE="$(cygpath -w ~)" build/prompts-venv/Scripts/python.exe -m PyInstaller --noconfirm --clean --log-level WARN \
    --distpath build/helper --workpath build/pyinstaller-prompts tools/zaprompts.spec
build/helper/zaprompts/zaprompts.exe --xbox-attack-layout-version  # refuse a ZIP with an older/incomplete helper
# 3. the LGPL FFmpeg, the exe (release: no console, log in lasrecomp.log) and zig with its runtime built ahead of time
SRC_FF=build/deps-win/src/ffmpeg-9.0.2.tar.xz
[ -f $SRC_FF ] || { mkdir -p build/deps-win/src; /c/Windows/System32/curl.exe -fsSL -o $SRC_FF https://ffmpeg.org/releases/ffmpeg-9.0.2.tar.xz; }
bash tools/build_deps_windows.sh
make -j"$(nproc)" B=$B DEPS="$PWD/build/deps-win" RELEASE=1 GENARCH="$GENARCH" GENOPT="$GENOPT" $B/lasrecomp.exe
! nm $B/lasrecomp.exe | grep -q ' f_70'  # (no game code inside)
FLAGS=$(make -s --eval='pv: ; @echo $(strip $(filter-out -Iruntime,$(GENFLAGS)))' B=$B GENARCH="$GENARCH" GENOPT="$GENOPT" pv)
bash tools/zig_slim.sh $FLAGS
# 4. the game file importer (self-contained: no .NET needed on the player's machine)
dotnet publish tools/zaimport -c Release -r win-x64 --self-contained true -p:PublishSingleFile=true \
    -p:EnableCompressionInSingleFile=true -p:DebugType=none -o build/zaimport > /dev/null

# 5. the folder
rm -rf build/dist-za && mkdir -p "$D/gamelib-src" "$D/zaimport"
cp $B/lasrecomp.exe $B/lasrecomp.dll.a "$D/"
# the release notes' last line: the start screen reads it to say whether updating compiles the game again
# (runtime/ui/launcher.mm update_thread) - paste build/release-gamelib.txt at the end of the notes
echo "<!-- zarecomp-gamelib: $(make -s gamelib-id B=$B RELEASE=1 GENARCH="$GENARCH" GENOPT="$GENOPT") -->" > build/release-gamelib.txt
cat build/release-gamelib.txt
cp -R build/helper/lasgen "$D/"
cp -R build/helper/zaprompts "$D/"
cp build/ooz/oodec.exe "$D/zaprompts/"
cp third_party/ooz/COPYING "$D/zaprompts/COPYING-GPLv3.txt"
cp third_party/ooz/README.ZARecomp.md "$D/zaprompts/README-ooz.md"
cp -R build/zig-slim "$D/zig"
cp build/zaimport/zaimport.exe "$D/zaimport/"
cp runtime/cpu.h runtime/simd.h runtime/simd_fp.h runtime/gamelib.h runtime/modlib.h tools/gamelib_entry.c tools/modlib_entry.c runtime/hle/hle_symbols.txt \
    "$D/gamelib-src/"
cp docs/icon/icon_1024.png "$D/icon.png"
cp third_party/fonts/Baloo2/Baloo2-SemiBold.ttf "$D/"
cp third_party/fonts/Baloo2/OFL.txt "$D/Baloo2-OFL.txt"
cp README.md LICENSE "$D/"
cp recomplauncher.json "$D/"
mkdir -p "$D/docs"
cp docs/XBOX-ATTACK-LAYOUT.md "$D/docs/"
[ -f README.pt-BR.md ] && cp README.pt-BR.md "$D/"
# DirectX 12 (F1 > Display > Graphics API): the patched Dozen, dxil.dll and its DLLs in dx12/, the Agility SDK's
# D3D12Core.dll in D3D12/ (tools/dx12/build_dozen.sh, made here once)
[ -f build/dx12/dx12/vulkan_dzn.dll ] || bash tools/dx12/build_dozen.sh
cp -R build/dx12/dx12 build/dx12/D3D12 "$D/"
cp build/dx12/Mesa-LICENSE.rst build/dx12/D3D12-Agility-LICENSE.txt "$D/dx12/"
cp tools/dx12/dozen-za.patch "$D/dx12/"  # (the changes to Mesa 26.2.5, as its MIT licence lets us ship them)
cp tools/za/za-default.ini "$D/za-default.ini"  # (not larecomp.ini: the first run copies it, runtime/paths.c - a new zip unzipped over an install keeps the player's own)
# (every DLL but Windows' own and the Vulkan loader: also when copies sit next to the exe in $B, a dev setup. MSYS2's
# UCRT64 runtime first: Git Bash's own /mingw64 has an older libgcc / libstdc++ of another C runtime. A file that
# isn't there is skipped: what an antivirus injects into every process lists too - Kaspersky's klhkum.dll, at a
# "/c/BALROOT/Device/..." path with spaces - and isn't ours to ship)
PATH="$PWD/build/deps-win/bin:/c/msys64/ucrt64/bin:$PATH" ldd $B/lasrecomp.exe | awk 'tolower($3) !~ /^\/c\/windows\// && !/vulkan-1/ {print $3}' | sort -u |
    while read -r f; do cp "$f" "$D/" 2>/dev/null || echo "dist.sh: skipped $f (not a file MSYS2's cp sees)"; done
for f in SDL3.dll libshaderc_shared.dll libgcc_s_seh-1.dll libstdc++-6.dll libwinpthread-1.dll; do
    [ -f "$D/$f" ] || { echo "dist.sh: $f missing from the package (ldd didn't find it)"; exit 1; }
done
! ls "$D" | grep -iE 'x264|x265|xvid|postproc'  # (no GPL codec libraries in the release)
# AMD FSR 3.1 (runtime/nvn/vulkan/fsr3.cpp, loaded at run time; third_party/ffx_api/README.ZARecomp.md): AMD's signed
# DLLs from the SDK's v2.4.0 tag, downloaded once, hash checked, with the SDK's licence (it asks for its notice)
FFX=build/ext/ffx-2.4.0
for p in "amd_fidelityfx_loader_vk.dll 38a56a01fb3565c0757d9f5c1e4e69de4b65e5f2e5769b323b200dc1f142bab9" \
         "amd_fidelityfx_upscaler_vk.dll 4a7e895af6e0b615d40a84d59eb8c2b1054ad91cdd0c739567940270d51bdab7"; do
    set -- $p
    mkdir -p $FFX
    [ -f $FFX/$1 ] || { /c/Windows/System32/curl.exe -fsSL -o $FFX/$1.part \
        "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/v2.4.0/Kits/FidelityFX/signedbin/$1" &&
        mv $FFX/$1.part $FFX/$1; }  # (.part: a cut download isn't taken for the file)
    echo "$2 *$FFX/$1" | sha256sum -c --quiet
    cp $FFX/$1 "$D/"
done
cp third_party/ffx_api/LICENSE.md "$D/AMD-FSR-LICENSE.md"
# Intel's XeSS library is the player's own to bring (runtime/nvn/vulkan/xess.c): never in the release
if find "$D" -iname 'libxess*' -o -iname 'libxell*' | grep .; then echo "dist.sh: Intel's files above don't belong in the release"; exit 1; fi
# program-files.txt: "<SHA-256> <size> <path>" for every .exe / .dll shipped - the start screen checks them against it
# (runtime/ui/launcher.mm program_check: a virus that infects programs changed them on #332's PCs). Written last.
py -3 - "$D" <<'EOF'
import hashlib, os, sys
root = sys.argv[1]
rows = []
for d, _, files in os.walk(root):
    for f in files:
        if f.lower().endswith(('.exe', '.dll')):
            p = os.path.join(d, f)
            h = hashlib.sha256(open(p, 'rb').read()).hexdigest()
            rows.append(f"{h} {os.path.getsize(p)} {os.path.relpath(p, root).replace(os.sep, '/')}")
open(os.path.join(root, 'program-files.txt'), 'w', newline='\n').write('\n'.join(sorted(rows, key=lambda r: r.split(' ', 2)[2])) + '\n')
print(f'program-files.txt: {len(rows)} files')
EOF
du -sh "$D"
if [ "${ZIP:-0}" = 1 ]; then
    (cd build/dist-za && /c/Windows/System32/tar.exe -a -cf ZA-Recomp-windows.zip "ZA Recomp")
    ls -la build/dist-za/ZA-Recomp-windows.zip
fi
