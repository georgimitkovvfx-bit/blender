# SPDX-FileCopyrightText: 2011-2022 Blender Authors
#
# SPDX-License-Identifier: Apache-2.0

# This suppresses the warning "This file includes at least one deprecated or antiquated
# header which may be removed without further notice at a future date", which is caused
# by the USD library including <ext/hash_set> on Linux. This has been reported at:
# https://github.com/PixarAnimationStudios/USD/issues/1057.
if(UNIX AND NOT APPLE)
  add_definitions(-D_GLIBCXX_PERMIT_BACKWARD_HASH)
endif()
if(WIN32)
  # We need to keep BOOST_DEBUG_PYTHON for the vendored copy of boost inside USD.
  add_definitions(-DBOOST_DEBUG_PYTHON)
  # Silence warnings from HD_DECLARE_DATASOURCE macro defined in USD headers.
  add_definitions(-D_SILENCE_CXX20_OLD_SHARED_PTR_ATOMIC_SUPPORT_DEPRECATION_WARNING)
endif()

# Pre-compiled Linux libraries are made with GCC, and USD uses some extensions
# which lead to an incompatible ABI for Clang. Using those extensions with
# Clang as well works around the issue.
if(UNIX AND NOT APPLE)
  if(CMAKE_C_COMPILER_ID MATCHES "Clang")
    if(DEFINED LIBDIR)
      add_definitions(-DARCH_HAS_GNU_STL_EXTENSIONS)
    endif()
  endif()
endif()

# USD headers use deprecated TBB headers, silence warning.
add_definitions(-DTBB_SUPPRESS_DEPRECATED_MESSAGES=1)

if(WIN32)
  # Some USD library headers trigger the "unreferenced formal parameter"
  # warning alert.
  # Silence them by restore warn C4100 back to w4
  remove_c_and_cxx_flag("/w34100")
  if(CMAKE_SYSTEM_PROCESSOR STREQUAL "ARM64")
    # USD currently does not support the new preprocessor,
    # so we remove it here and disable sse2neon
    remove_c_and_cxx_flag("/Zc:preprocessor")
    add_definitions(-DDISABLE_SSE2NEON)
  endif()
endif()

if(WITH_OPENGL_BACKEND)
  add_definitions(-DWITH_OPENGL_BACKEND)
endif()

# USDNODES: vulkan_readback.cc uses USD's hgiVulkan, whose headers include Vulkan's and VMA's.
if(WITH_VULKAN_BACKEND)
  add_definitions(-DWITH_VULKAN_BACKEND)
endif()

set(INC
  ../../../../intern/guardedalloc
  ../../blenlib
  ../../makesdna
  ../../makesrna
  ../../io/usd
  ../../gpu/intern
  ../../draw
  ../../draw/intern
  ../../python/intern
  # RNA_prototypes.hh
  ${CMAKE_BINARY_DIR}/source/blender/makesrna
  ..
)

set(INC_SYS
)

if(WITH_VULKAN_BACKEND)
  list(APPEND INC_SYS
    ../../../../extern/vulkan_memory_allocator
    ${VULKAN_INCLUDE_DIRS}
  )
endif()

set(LIB
  PRIVATE bf::blenkernel
  PRIVATE bf::blenlib
  PRIVATE bf::depsgraph
  PRIVATE bf::gpu
  PRIVATE bf::imbuf
  PRIVATE bf::intern::clog
  bf_io_usd
  PRIVATE bf::nodes
  PRIVATE bf::dependencies::optional::python
  PRIVATE bf::dependencies::optional::usd
  PRIVATE bf::dependencies::optional::tbb
  PRIVATE bf::dependencies::epoxy
  PRIVATE bf::dependencies::gflags
  PRIVATE bf::dependencies::eigen
)

set(SRC
  camera.cc
  engine.cc
  final_engine.cc
  light_tasks_delegate.cc
  pick_task_delegate.cc
  preview_engine.cc
  python.cc
  render_task_delegate.cc
  sample_scene_index.cc
  stage_scene.cc
  vulkan_readback.cc
  viewport_engine.cc

  camera.hh
  engine.hh
  final_engine.hh
  light_tasks_delegate.hh
  pick_task_delegate.hh
  preview_engine.hh
  render_task_delegate.hh
  settings.hh
  sample_scene_index.hh
  stage_scene.hh
  vulkan_readback.hh
  viewport_engine.hh
)

if(WITH_VULKAN_BACKEND)
  # USDNODES: Vulkan's functions as Blender calls them, through volk's tables.
  list(APPEND LIB
    PRIVATE bf::extern::volk
  )
endif()

blender_add_lib(bf_render_hydra "${SRC}" "${INC}" "${INC_SYS}" "${LIB}")

# RNA_prototypes.hh
add_dependencies(bf_render_hydra bf_rna)
