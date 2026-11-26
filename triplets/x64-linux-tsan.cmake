# Dependencies built with ThreadSanitizer instrumentation, using Clang 18.
#
# Why instrument dependencies: TSan only understands synchronisation in code it instrumented;
# an uninstrumented Drogon/GoogleTest would produce false race reports.
#
# Why Clang and not GCC: GCC 13's libtsan aborts at startup on this kernel
# ("FATAL: ThreadSanitizer: unexpected memory mapping") because the kernel randomises mmap
# addresses with more bits than that runtime expects. Clang 18's runtime handles it.
# The compiler comes from CC/CXX, which the `tsan` configure preset sets; GCC- and Clang-TSan
# runtimes cannot be mixed, so the project and every dependency use Clang here.
set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_CMAKE_SYSTEM_NAME Linux)
set(VCPKG_BUILD_TYPE release)
set(VCPKG_ENV_PASSTHROUGH CC CXX)
set(VCPKG_C_FLAGS "-fsanitize=thread -g")
set(VCPKG_CXX_FLAGS "-fsanitize=thread -g")
set(VCPKG_LINKER_FLAGS "-fsanitize=thread")
