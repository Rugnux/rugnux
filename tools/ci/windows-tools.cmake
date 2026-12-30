# SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only
#
# What the Windows build needs beside Visual Studio, CMake and Ninja, into a directory of its own: CUDA 13.4.3,
# Qt 6.11.1 and NSIS 3.10, from the archives of their makers. Nothing is installed on the machine.
#
#   cmake -DDEST=ci-tools [-DARM64=ON] -P tools/ci/windows-tools.cmake
#
# gives ci-tools/cuda (CUDA_PATH), ci-tools/qt (CMAKE_PREFIX_PATH) and ci-tools/nsis (PATH). For Windows on
# ARM64 there is no CUDA.
get_filename_component(DEST "${DEST}" ABSOLUTE)

function(get dir url sha256)
    message(STATUS "${url}")
    file(DOWNLOAD "${url}" ${DEST}/archive EXPECTED_HASH SHA256=${sha256} TLS_VERIFY ON)
    file(ARCHIVE_EXTRACT INPUT ${DEST}/archive DESTINATION ${dir})
    file(REMOVE ${DEST}/archive)
endfunction()

# The archives of CUDA and NSIS hold everything in one directory, which is left out; those of Qt do not
function(get_inner dir url sha256)
    get(${DEST}/unpacked ${url} ${sha256})
    file(GLOB inner ${DEST}/unpacked/*)
    file(COPY ${inner}/ DESTINATION ${dir})
    file(REMOVE_RECURSE ${DEST}/unpacked)
endfunction()

# Versions and checksums: https://developer.download.nvidia.com/compute/cuda/redist/redistrib_13.4.3.json
# Not 12.9: its CUB does not compile on Windows for sm_100 and up.
function(get_cuda name version sha256)
    get_inner(${DEST}/cuda https://developer.download.nvidia.com/compute/cuda/redist/${name}/windows-x86_64/${name}-windows-x86_64-${version}-archive.zip ${sha256})
endfunction()
if (NOT ARM64)
    get_cuda(cuda_nvcc 13.4.92 23950047aa5405993129a982a99924b4e6d5eb9bc312300030f3afd9b3b49ea4)
    get_cuda(cuda_crt 13.4.92 a38e3aa75e259128a1c7fb46e706182e4babca407cd3f3c447d21ab7fb14c7fd)
    get_cuda(libnvvm 13.4.92 64fa39ad6332d6c40a02115d64827272f6befbc86e50568254f44d37d924e10b)
    get_cuda(cuda_cudart 13.4.92 621a70c4778287b1abf8c27c61b841d797fda2aeff01033374dd19624bcfa249)
    get_cuda(cuda_nvtx 13.4.92 a3bd5041778b63a95e63009c044e93b4d569b7dca5693d6b12884e04d1d39d06)
    get_cuda(cccl 13.3.4.3.1 17d0ca1592c0dfc974a5fc39f470a6b7bae40da239e3e19bd0752017735acbca)
endif()

if (ARM64)
    set(qt windows_arm64/desktop/qt6_6111/qt6_6111)
    set(qt_compiler win64_msvc2022_arm64)
    set(qt_system Windows-Windows_11_23H2-MSVC2022-Windows-Windows_11_23H2-AARCH64)
else()
    set(qt windows_x86/desktop/qt6_6111/qt6_6111_msvc2022_64)
    set(qt_compiler win64_msvc2022_64)
    set(qt_system Windows-Windows_11_24H2-MSVC2022-Windows-Windows_11_24H2-X86_64)
endif()
function(get_qt package module sha256)
    get(${DEST}/qt https://download.qt.io/online/qtsdkrepository/${qt}/${package}.${qt_compiler}/6.11.1-0-202605090529${module}-${qt_system}.7z ${sha256})
endfunction()
if (ARM64)
    get_qt(qt.qt6.6111 qtbase 140c316d376cb46017c32e4e1dfe5e4b3ffc959856314c8dde1adfdc2995d110)
    get_qt(qt.qt6.6111 qtsvg 75405e4f01525b6cc87c832e2ef9b61ce6e14dbeb898235a6fba7b88c2f32f22)
    get_qt(qt.qt6.6111 qttools 64e9e19c3e854f20d1de18e617dd641f6dd46d2a560040fb73d0ec664dc393bb)
    get_qt(qt.qt6.6111 qttranslations 60b605002aa8a4313dc2699cfdb01f26c848b4e7d833870499550a3f43158b7b)
    get_qt(qt.qt6.6111.addons.qtcharts qtcharts 4daa767407f3f466171c18661aae8a8ff6f16ef9e6b54ca85f86119f395daca4)
else()
    get_qt(qt.qt6.6111 qtbase 7f97edc3937fec7383eb865e010ed5128155bf9c80a563abca450860f3e9bef5)
    get_qt(qt.qt6.6111 qtsvg 1d75ccf1f1a8fc78612c2c78bc2448f8f68949096d38ff9afe21980e0cb3d9b5)
    get_qt(qt.qt6.6111 qttools 748f455851e0d81cd0e65232f6110840eda2bb980c4a4abf7e58ce97c2ff0f71)   # lconvert, for windeployqt
    get_qt(qt.qt6.6111 qttranslations 2da76e41de1ed46542b8648e5d92b18f916817fac1d76121a209d72a0123093c)
    get_qt(qt.qt6.6111.addons.qtcharts qtcharts fc1c6a0ab681f0657be393f4e43182d461a3498bbbc32ffab4128f9c99a87b01)
endif()

get_inner(${DEST}/nsis https://downloads.sourceforge.net/project/nsis/NSIS%203/3.10/nsis-3.10.zip
    fcdce3229717a2a148e7cda0ab5bdb667f39d8fb33ede1da8dabc336bd5ad110)
