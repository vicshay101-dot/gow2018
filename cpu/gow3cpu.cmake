# libgow3cpu.so: guest_cpu.h on FEXCore, linked statically against FEX's libraries.
set(GOW3CPU_DIR "${CMAKE_CURRENT_LIST_DIR}")
add_library(gow3cpu SHARED "${GOW3CPU_DIR}/guest_cpu_fex.cpp" "${GOW3CPU_DIR}/host_call_arm64.S")
target_include_directories(gow3cpu PRIVATE "${GOW3CPU_DIR}/../src" "${CMAKE_SOURCE_DIR}/Source" "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(gow3cpu PRIVATE FEXCore Common JemallocLibs fmt::fmt)
target_link_options(gow3cpu PRIVATE -Wl,--no-undefined)
target_compile_options(gow3cpu PRIVATE ${FEX_TUNE_COMPILE_FLAGS})
set_target_properties(gow3cpu PROPERTIES
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
  C_VISIBILITY_PRESET hidden
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN TRUE)

if(ANDROID)
  # Embedded FEX runs no FEXServer. Its Linux IPC client also requires a noexcept
  # std::function assignment unsupported by libc++; keep it out of Android Common.
  # Adapted from Bloodborne-Android cpu/bbcpu.cmake at 2e472653.
  get_target_property(gow3_common_sources Common SOURCES)
  list(FILTER gow3_common_sources EXCLUDE REGEX "FEXServerClient\\.cpp$")
  set_target_properties(Common PROPERTIES SOURCES "${gow3_common_sources}")
endif()
if(ANDROID)
  target_compile_options(FEXCore_Base PRIVATE -include "${GOW3CPU_DIR}/bionic_compat.h")
endif()

# Optional hybrid AOT+FEX target built by tools/android/bionic/build_aot_cpu.sh.
# Reuses the already-built FEXCore static libraries without altering production libgow3cpu.so.
if(GOW3_AOT_SRC AND EXISTS "${GOW3_AOT_SRC}/guest_cpu_aot.cpp")
  add_library(gow3cpu_aot SHARED
    "${GOW3_AOT_SRC}/guest_cpu_aot.cpp"
    "${GOW3_AOT_SRC}/guest_cpu_native.cpp"
    "${GOW3CPU_DIR}/guest_cpu_fex.cpp"
    "${GOW3CPU_DIR}/host_call_arm64.S")
  target_compile_definitions(gow3cpu_aot PRIVATE BB_AOT_FALLBACK=1 BB_AOT_FEX_STATE=1)
  target_include_directories(gow3cpu_aot PRIVATE
    "${GOW3_AOT_SRC}"
    "${GOW3CPU_DIR}"
    "${GOW3CPU_DIR}/../src"
    "${CMAKE_SOURCE_DIR}/Source"
    "${CMAKE_BINARY_DIR}/generated")
  target_link_libraries(gow3cpu_aot PRIVATE FEXCore Common JemallocLibs fmt::fmt dl m)
  target_link_options(gow3cpu_aot PRIVATE -Wl,--no-undefined)
  target_compile_options(gow3cpu_aot PRIVATE ${FEX_TUNE_COMPILE_FLAGS} -fno-strict-aliasing)
  set_target_properties(gow3cpu_aot PROPERTIES
    OUTPUT_NAME "gow3cpu"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/aot"
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN TRUE)
endif()
