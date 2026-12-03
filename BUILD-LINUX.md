# Linux x86_64 release builds

Core builds keep the existing CMake profiles. They do not need a media SDK.
Set TDLUA_LINUX_RELEASE for packaged Linux x86_64 modules. The release
profile links TDLib into tdlua.so for either backend, removes install
RUNPATH and restricts ELF exports to the Lua entry point and the readiness
ABI used by external hosts. Each module matches a specific Lua ABI.

## Prepare the SDK

For an archive-based build, extract the accompanying upstream source archive and
copy its td and base64 directories into the matching paths in the TDLua source
tree. The tg_owt and tgcalls snapshots and the FFmpeg tarball are also in that
archive. The CMake revision checks require the pinned dependency git checkouts.
Use the snapshots to verify corresponding source, and use matching checkouts
to build. Initialize the pinned td and base64 submodules. Build and install TDLib 1.8.71
from the repository's td revision using the same compiler and system ABI as the
TDLua artifact. For native, configure a bundled native TDLua build from this same
source checkout and build the tl-parser and tdtl targets. Export its build path as
TDLUA_TDLIB_CODEGEN_BUILD_DIR. The remaining builds can reuse the same TDLib SDK.

For media, check out TelegramMessenger/tgcalls at
f0bffbb7ba91a4b95136f9bd9354d3eae9226b7a and desktop-app/tg_owt at
a9d098a8f126dff818889d56f4241d7d2aaac9c1. Initialize the tg_owt submodules
recursively. Build a static PIC tg_owt install using its upstream CMake
configuration with the FFmpeg SDK below on PKG_CONFIG_PATH. Keep that SDK and
the headers from the same FFmpeg major version on the host. The module
compiles the required tgcalls sources directly. A prebuilt tgcalls shared object
is not part of this procedure.

Download the official FFmpeg 9.1 source tarball. The build script checks its
digest. The codec SDK is static PIC and contains the H.264/AAC decoder and MP4
demuxer for qualified Broadcast content. It has selected other demuxers and
decoders, but provides no network ingest or command-line encoder. RTMPS uses
an external publisher.

~~~sh
tools/release/build-ffmpeg.sh ./ffmpeg-9.1.tar.xz ./ffmpeg-work
tools/release/build-owt.sh /src/tg_owt ./ffmpeg-work/ffmpeg-lgpl ./owt-build ./owt-sdk
export TDLUA_TD_CMAKE_DIR=/sdk/td/lib/cmake/Td
export TDLUA_TGCALLS_SOURCE_DIR=/src/tgcalls
export TDLUA_TG_OWT_SOURCE_DIR=/src/tg_owt
export TDLUA_TG_OWT_CMAKE_DIR=/sdk/tg_owt/lib/cmake/tg_owt
export TDLUA_FFMPEG_ROOT=/sdk/ffmpeg-work/ffmpeg-lgpl
tools/release/configure-linux.sh . ./out json 5.2 media TESTS_OFF
cmake --build ./out --target tdlua
cmake --install ./out --prefix ./stage
tools/release/verify-linux-elf.sh ./stage/lib/lua/5.2/tdlua.so
~~~

Use native 5.3 for the corresponding native variant. Use core instead of
media to omit tg_owt and FFmpeg. For development keep tests enabled in a
separate build. For non-Linux targets use the existing core build workflow.

The native module uses the host Lua, C++ runtime, TLS providers and other
libraries listed by the ELF audit. Match the deployment host's ABI and symbol
version floors. Installing this profile does not make an arbitrary older
Linux distribution ABI-compatible. Redistribution requires the corresponding
sources, notices and a means of rebuilding and relinking the package.
