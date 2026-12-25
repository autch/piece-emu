# Triplet for the distributed Windows binaries.
#
# The C/C++ runtime is linked statically so that users do not need the Visual
# C++ redistributable.  SDL3 and libusb stay DLLs: both have a plain C API that
# does not share CRT objects with the caller, and libusb is LGPL.
set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE static)
if(PORT MATCHES "^(sdl3|libusb)$")
    set(VCPKG_LIBRARY_LINKAGE dynamic)
else()
    set(VCPKG_LIBRARY_LINKAGE static)
endif()
set(VCPKG_BUILD_TYPE release)
