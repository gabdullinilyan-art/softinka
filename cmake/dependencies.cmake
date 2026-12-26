# ---------------- ThirdParty ----------------
set(IMGUI_DIR "${PROJECT_SOURCE_DIR}/third_party/imgui")
set(MH_DIR "${PROJECT_SOURCE_DIR}/third_party/minhook")

add_library(imgui STATIC
    "${IMGUI_DIR}/imgui.cpp"
    "${IMGUI_DIR}/imgui_draw.cpp"
    "${IMGUI_DIR}/imgui_tables.cpp"
    "${IMGUI_DIR}/imgui_widgets.cpp"
    "${IMGUI_DIR}/imgui_demo.cpp"
    "${IMGUI_DIR}/backends/imgui_impl_win32.cpp"
    "${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp"
    "${IMGUI_DIR}/backends/imgui_impl_dx11.cpp"
)
target_include_directories(imgui PUBLIC "${IMGUI_DIR}" "${IMGUI_DIR}/backends")
target_link_libraries(imgui PUBLIC opengl32 dxgi d3d11)

add_library(minhook STATIC
    "${MH_DIR}/src/buffer.c"
    "${MH_DIR}/src/hook.c"
    "${MH_DIR}/src/trampoline.c"
    "${MH_DIR}/src/hde/hde64.c"
)
target_include_directories(minhook PUBLIC "${MH_DIR}/include")

