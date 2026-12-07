# Third-party dependencies.
#
# glm, SDL, imgui, vk-bootstrap and tinygltf are git submodules; stb is a submodule of
# loose headers, and DLSS one of headers plus prebuilt binaries. Vulkan itself is
# not vendored -- it comes from the installed SDK and is located by
# find_package(Vulkan) in the root CMakeLists.

set(AQUARIUS_SUBMODULES glm SDL imgui vk-bootstrap VulkanMemoryAllocator tinygltf stb)
if(AQUARIUS_DLSS)
    list(APPEND AQUARIUS_SUBMODULES DLSS)
endif()

foreach(dep IN LISTS AQUARIUS_SUBMODULES)
    if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/${dep}/.git)
        message(FATAL_ERROR
            "third-party/${dep} is empty. The dependencies are git submodules; run:\n"
            "    git submodule update --init --recursive")
    endif()
endforeach()

# Third-party code is not ours to lint.
if(MSVC)
    add_compile_options(/W0)
else()
    add_compile_options(-w)
endif()

# --- glm --------------------------------------------------------------------
# Header-only: GLM_BUILD_LIBRARY OFF makes glm::glm an INTERFACE target.
set(GLM_BUILD_LIBRARY OFF CACHE BOOL "" FORCE)
set(GLM_BUILD_TESTS   OFF CACHE BOOL "" FORCE)
set(GLM_BUILD_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory(glm)

# --- SDL --------------------------------------------------------------------
# Pinned to release-3.4.16. Built static so the engine stays one self-contained
# executable like every other dependency here: no SDL3.dll to copy next to the
# exe, so F5 works straight out of the build tree. Flip SDL_SHARED back on (and
# SDL_STATIC off) to let users swap SDL underneath a shipped build -- SDL3::SDL3
# aliases whichever of the two is enabled.
set(SDL_SHARED       OFF CACHE BOOL "" FORCE)
set(SDL_STATIC       ON  CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_TESTS        OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES     OFF CACHE BOOL "" FORCE)
set(SDL_INSTALL      OFF CACHE BOOL "" FORCE)
set(SDL_UNINSTALL    OFF CACHE BOOL "" FORCE)
# Vulkan surface creation is the whole reason SDL is here.
set(SDL_VULKAN       ON  CACHE BOOL "" FORCE)
# XTest is only used for synthetic input. SDL treats a missing libxtst as a
# hard error, so turn that backend off when the header is not installed.
if(UNIX AND NOT APPLE)
    find_path(AQUARIUS_XTEST_INCLUDE X11/extensions/XTest.h)
    if(NOT AQUARIUS_XTEST_INCLUDE)
        set(SDL_X11_XTEST OFF CACHE BOOL "" FORCE)
    endif()
endif()
add_subdirectory(SDL)

# --- imgui ------------------------------------------------------------------
# Pinned to v1.92.9b. Dear ImGui ships no build system by design: you compile the
# core plus exactly the backends you use. Ours are SDL3 (windowing/input) and
# Vulkan (rendering), which is why this target has to come after SDL above.
#
# To switch to the docking/multi-viewport branch, check the submodule out at
# v1.92.9b-docking instead -- the file list below is identical, so nothing here
# needs to change.
set(AQUARIUS_IMGUI_DIR ${CMAKE_CURRENT_SOURCE_DIR}/imgui)
add_library(imgui STATIC
    ${AQUARIUS_IMGUI_DIR}/imgui.cpp
    ${AQUARIUS_IMGUI_DIR}/imgui_draw.cpp
    ${AQUARIUS_IMGUI_DIR}/imgui_tables.cpp
    ${AQUARIUS_IMGUI_DIR}/imgui_widgets.cpp
    # The demo window is the reference for every widget and the fastest way to
    # confirm the backends are wired up; drop it once that stops being useful.
    ${AQUARIUS_IMGUI_DIR}/imgui_demo.cpp
    ${AQUARIUS_IMGUI_DIR}/backends/imgui_impl_sdl3.cpp
    ${AQUARIUS_IMGUI_DIR}/backends/imgui_impl_vulkan.cpp
)
target_include_directories(imgui PUBLIC
    ${AQUARIUS_IMGUI_DIR}
    ${AQUARIUS_IMGUI_DIR}/backends
)
# imgui_impl_vulkan.cpp calls Vulkan directly and imgui_impl_sdl3.cpp calls SDL;
# both backend headers are included by our own code, so these stay PUBLIC.
target_link_libraries(imgui PUBLIC Vulkan::Vulkan SDL3::SDL3)

# --- vk-bootstrap -----------------------------------------------------------
# Picks up Vulkan::Headers from the find_package(Vulkan) already done at the
# root, so it will not reach for the network via FetchContent.
set(VK_BOOTSTRAP_TEST    OFF CACHE BOOL "" FORCE)
set(VK_BOOTSTRAP_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory(vk-bootstrap)

# --- VulkanMemoryAllocator --------------------------------------------------
# Header-only upstream: its CMakeLists exposes the headers as an INTERFACE
# target, and we compile the implementation ourselves in one TU, as with stb.
set(VMA_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory(VulkanMemoryAllocator)

add_library(vma STATIC impl/vma_impl.cpp)
target_link_libraries(vma PUBLIC GPUOpen::VulkanMemoryAllocator Vulkan::Vulkan)

# --- stb --------------------------------------------------------------------
# stb ships no build system: its headers are both declaration and definition, so
# the implementations get compiled exactly once, here.
add_library(stb STATIC impl/stb_impl.cpp)
target_include_directories(stb PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/stb)

# --- tinygltf ---------------------------------------------------------------
# Pinned to v2.9.7, the last release of the header-only C++ API (upstream HEAD is
# now the unrelated pure-C v3 rewrite).
#
# tinygltf's own CMakeLists is deliberately not used. Its compiled target builds
# tiny_gltf.cc, which defines STB_IMAGE_IMPLEMENTATION against tinygltf's own
# vendored copies of the stb headers -- that would duplicate every stbi_* symbol
# the stb target above already defines, and link two different versions of stb
# into one binary. We compile the implementation ourselves instead.
#
# For the same reason the tinygltf source directory is not placed on the include
# path directly: it holds a vendored stb_image.h (v2.28) that would shadow the
# stb submodule's (v2.30), leaving us with one version's declarations and the
# other's definitions. Copying only the headers tinygltf actually needs into a
# clean directory keeps exactly one stb reachable.
set(AQUARIUS_TINYGLTF_INCLUDE ${CMAKE_CURRENT_BINARY_DIR}/tinygltf-include)
configure_file(tinygltf/tiny_gltf.h ${AQUARIUS_TINYGLTF_INCLUDE}/tiny_gltf.h COPYONLY)
configure_file(tinygltf/json.hpp    ${AQUARIUS_TINYGLTF_INCLUDE}/json.hpp    COPYONLY)

add_library(tinygltf STATIC impl/tinygltf_impl.cpp)
target_include_directories(tinygltf PUBLIC ${AQUARIUS_TINYGLTF_INCLUDE})
# Only the implementation TU pulls in stb; the declarations in tiny_gltf.h do
# not, so consumers are unaffected and these stay PRIVATE.
target_compile_definitions(tinygltf PRIVATE
    TINYGLTF_NO_INCLUDE_STB_IMAGE
    TINYGLTF_NO_INCLUDE_STB_IMAGE_WRITE
)
target_link_libraries(tinygltf PUBLIC stb)

# --- DLSS -------------------------------------------------------------------
# Pinned to v310.9.1 (DLSS 4.5). The NGX SDK ships no build system, just headers,
# a prebuilt import library, and the per-feature runtime libraries that the
# driver core (nvngx.dll / libnvidia-ngx.so.1) loads on demand:
#   *dlssd*  Ray Reconstruction (denoise + upscale; what a path tracer wants)
#   *dlss*   Super Resolution
#   *dlssg*  Frame Generation -- not copied: it also needs the app to pace
#            presentation itself, which the engine does not do.
#
# The repo is large (~1.4 GB: every platform's binaries, dev and rel), hence
# shallow = true in .gitmodules.
if(AQUARIUS_DLSS)
    if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
        message(FATAL_ERROR
            "DLSS is only set up for 64-bit builds. Configure with -DAQUARIUS_DLSS=OFF.")
    endif()
    if(NOT WIN32 AND NOT (UNIX AND NOT APPLE))
        message(FATAL_ERROR
            "DLSS is only set up for 64-bit Windows and Linux. Configure with -DAQUARIUS_DLSS=OFF.")
    endif()

    if(NOT AQUARIUS_DLSS_DLL_FLAVOR MATCHES "^(dev|rel)$")
        message(FATAL_ERROR "AQUARIUS_DLSS_DLL_FLAVOR must be dev or rel, not '${AQUARIUS_DLSS_DLL_FLAVOR}'")
    endif()

    set(AQUARIUS_DLSS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/DLSS)

    # An INTERFACE library rather than an IMPORTED one, so the Windows
    # per-config choice can be a generator expression.
    add_library(dlss INTERFACE)
    # SYSTEM keeps the engine's warnings from reporting issues in NVIDIA's headers.
    target_include_directories(dlss SYSTEM INTERFACE ${AQUARIUS_DLSS_DIR}/include)
    target_compile_definitions(dlss INTERFACE AQUARIUS_DLSS)
    # The _vk headers use Vulkan types but do not include vulkan.h themselves.
    target_link_libraries(dlss INTERFACE Vulkan::Vulkan)

    if(WIN32)
        set(AQUARIUS_DLSS_LIB_DIR ${AQUARIUS_DLSS_DIR}/lib/Windows_x86_64)

        # nvsdk_ngx comes in one variant per MSVC runtime, and each stamps its
        # runtime and _ITERATOR_DEBUG_LEVEL into the object files, so linking the
        # wrong one fails with LNK2038. CMake's default runtime is /MDd (iterator
        # level 2) for Debug and /MD (level 0) for everything else, which is _d_dbg
        # and _d respectively. If the engine ever switches to the static CRT
        # (MSVC_RUNTIME_LIBRARY), these become nvsdk_ngx_s_dbg / nvsdk_ngx_s.
        target_link_libraries(dlss INTERFACE
            $<IF:$<CONFIG:Debug>,${AQUARIUS_DLSS_LIB_DIR}/x64/nvsdk_ngx_d_dbg.lib,${AQUARIUS_DLSS_LIB_DIR}/x64/nvsdk_ngx_d.lib>
        )

        # The root CMakeLists copies these next to the executable after each build.
        set(AQUARIUS_DLSS_RUNTIME_DLLS
            ${AQUARIUS_DLSS_LIB_DIR}/${AQUARIUS_DLSS_DLL_FLAVOR}/nvngx_dlssd.dll
            ${AQUARIUS_DLSS_LIB_DIR}/${AQUARIUS_DLSS_DLL_FLAVOR}/nvngx_dlss.dll
            PARENT_SCOPE
        )
    else()
        set(AQUARIUS_DLSS_LIB_DIR ${AQUARIUS_DLSS_DIR}/lib/Linux_x86_64)
        set(AQUARIUS_DLSS_STATIC_LIB ${AQUARIUS_DLSS_LIB_DIR}/libnvsdk_ngx.a)
        if(NOT EXISTS ${AQUARIUS_DLSS_STATIC_LIB})
            message(FATAL_ERROR "Missing ${AQUARIUS_DLSS_STATIC_LIB}")
        endif()

        # One static library for every config. It dlopens libnvidia-ngx.so.1
        # (the driver) and libdl/libpthread, so those have to follow the archive.
        find_package(Threads REQUIRED)
        target_link_libraries(dlss INTERFACE
            ${AQUARIUS_DLSS_STATIC_LIB}
            ${CMAKE_DL_LIBS}
            Threads::Threads
        )

        # Sonames are the versioned filenames (libnvidia-ngx-dlssd.so.310.9.1).
        # Globs keep a SDK version bump from silently copying nothing.
        file(GLOB AQUARIUS_DLSS_DLSS_SO
            "${AQUARIUS_DLSS_LIB_DIR}/${AQUARIUS_DLSS_DLL_FLAVOR}/libnvidia-ngx-dlss.so.*")
        file(GLOB AQUARIUS_DLSS_DLSSD_SO
            "${AQUARIUS_DLSS_LIB_DIR}/${AQUARIUS_DLSS_DLL_FLAVOR}/libnvidia-ngx-dlssd.so.*")
        if(NOT AQUARIUS_DLSS_DLSS_SO OR NOT AQUARIUS_DLSS_DLSSD_SO)
            message(FATAL_ERROR
                "DLSS runtime libraries not found under "
                "${AQUARIUS_DLSS_LIB_DIR}/${AQUARIUS_DLSS_DLL_FLAVOR}")
        endif()
        set(AQUARIUS_DLSS_RUNTIME_DLLS
            ${AQUARIUS_DLSS_DLSS_SO}
            ${AQUARIUS_DLSS_DLSSD_SO}
            PARENT_SCOPE
        )
    endif()
endif()

# ---------------------------------------------------------------------------
# Solution Explorer grouping
# ---------------------------------------------------------------------------
#
# Every target under third-party/ goes into a "third-party" solution folder, so
# the Solution Explorer shows our engine first and the dependencies tucked away
# beneath it. Targets a dependency defines in its own CMakeLists get a nested
# folder named after that dependency -- SDL alone contributes several.
#
# This walks the directory tree rather than listing target names: a hardcoded
# list silently stops covering a dependency the moment it renames or adds a
# target, and the only symptom is a project quietly reappearing at the solution
# root. Adding a new submodule needs no change here.
function(aquarius_group_targets dir folder)
    get_property(targets DIRECTORY ${dir} PROPERTY BUILDSYSTEM_TARGETS)
    foreach(target IN LISTS targets)
        set_target_properties(${target} PROPERTIES FOLDER "${folder}")
    endforeach()

    get_property(subdirs DIRECTORY ${dir} PROPERTY SUBDIRECTORIES)
    foreach(subdir IN LISTS subdirs)
        get_filename_component(name ${subdir} NAME)
        aquarius_group_targets(${subdir} "${folder}/${name}")
    endforeach()
endfunction()

# Runs last so that every add_subdirectory() above has already defined its
# targets; BUILDSYSTEM_TARGETS only reports what exists at the time of the call.
aquarius_group_targets(${CMAKE_CURRENT_SOURCE_DIR} "third-party")
