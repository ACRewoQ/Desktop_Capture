# dc-gpu-contention: does the screen capture make the desktop stutter while a game keeps the GPU busy? (bug report
# 2026-12-27: mouse stutter in games until capd was killed). Compares capd's capture sources with the old way of
# handing the OS buffer back (tools/capbench's sources). Windows only, needs capd_core (FFmpeg).
add_executable(dc-gpu-contention
    main.cpp
    capture_old.cpp
    capture_new.cpp
    ../capbench/d3d.cpp
    ../capbench/source_wgc.cpp
    ../capbench/source_dda.cpp)
target_link_libraries(dc-gpu-contention PRIVATE capd_core dc_version d3d11 dxgi dcomp d3dcompiler dwmapi windowsapp)
dc_apply_options(dc-gpu-contention)
