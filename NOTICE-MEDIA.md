# Media dependency notices

TDLua is BSD-3-Clause. TDLib uses the Boost Software License 1.0.
The compiled media engine incorporates tgcalls under LGPL-3.0 and
tg_owt/WebRTC under its BSD terms and patent notice. The Linux release
profile incorporates the FFmpeg LGPL-2.1-or-later configuration described
in BUILD-LINUX.md. FFmpeg and tgcalls advertise their own licenses.
A static link does not replace the recipient's rights under those terms.

The release inventory records pins, link input names, binary digests
and host-provided libraries. The corresponding source archive includes
the project's sources, sources for incorporated libraries and their
repository notices. Keep these archives and the link materials available
with each redistributed binary. The link archive includes TDLua and
other link objects and a replay response file. Replace the relevant
static archive in the response file and run sh relink.sh with a compatible
toolchain and the host development libraries installed. A recipient may
modify and debug their recombined module as allowed under the relevant
library license. Preserve these rights in the downstream distribution terms.

Upstream guidance

- [FFmpeg license and distribution](https://ffmpeg.org/legal.html)
- [LGPL 2.1](https://www.gnu.org/licenses/old-licenses/lgpl-2.1.html)
- [LGPL 3.0](https://www.gnu.org/licenses/lgpl%2Bgpl-3.0-standalone.html)

The corresponding source bundle contains the exact upstream revisions and
FFmpeg release tarball. The TDLua source bundle contains the CMake compatibility
transformation applied to tgcalls AVIOContextImpl.cpp. Its generated source and
patch are also included in the independent review package. This change uses
FFmpeg-owned AVIO buffer allocation and preserves tgcalls' LGPL notice.
