# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# dEQP armhf (musl, Cortex-A8) cross toolchain for build-gles2-armhf.sh.
#
# CMake takes no compiler arguments inline, and the target and -mcpu have to
# ride along with every compile, so build-gles2-armhf.sh generates wrappers
# in $REPO/build/deqp-armhf/wrap that bake them in (mesa/cross/zigcc is the
# same compiler the armhf Mesa itself is built with); this file only points
# at them and at the armhf Mesa install, whose EGL, GLESv2, gbm and drm
# headers and libraries dEQP links against (SGX_DEQP_MESA, which
# build-gles2-armhf.sh sets). The cc/c++ wrappers put zig's directory on PATH.
# CMAKE_CURRENT_LIST_FILE is a file, so the first .. eats the name itself
# (unlike the shell's cd "$HERE/../../.."); hence four, to reach the repo.
get_filename_component(_repo "${CMAKE_CURRENT_LIST_FILE}/../../../.." ABSOLUTE)
set(_wrap "${_repo}/build/deqp-armhf/wrap")
set(_mesa "$ENV{SGX_DEQP_MESA}")

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR armv7)
set(CMAKE_C_COMPILER "${_wrap}/cc")
set(CMAKE_CXX_COMPILER "${_wrap}/c++")
set(CMAKE_AR "${_wrap}/ar" CACHE FILEPATH "")
set(CMAKE_RANLIB "${_wrap}/ranlib" CACHE FILEPATH "")
set(CMAKE_EXECUTABLE_FORMAT ELF)
set(CMAKE_BUILD_WITH_INSTALL_RPATH ON)

set(CMAKE_FIND_ROOT_PATH "$_mesa")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
