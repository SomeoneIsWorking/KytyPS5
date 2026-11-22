# Intel XeSS SDK headers (Super Resolution, Vulkan)

`inc/xess/xess.h` and `inc/xess/xess_vk.h` are copied unmodified from the Intel XeSS 3 SDK,
https://github.com/intel/xess (commit de0fb9c1c510661c571164e1418ceca8101dab69). The public headers are MIT licensed (`LICENSE.txt`).

Only the headers are here: `src/graphics/host_gpu/renderer/xess.cpp` loads `libxess.dll` at run
time (ASTROHYBRID_XESS=1). The DLL is in the SDK's `bin` folder and is redistributable in binary
form under the Intel Simplified Software License that comes with it; it goes next to the game.
