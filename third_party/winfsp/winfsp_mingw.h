/*
 * winfsp_mingw.h — include this instead of <winfsp/winfsp.h> when building with MinGW-w64.
 *
 * Fixes for WinFsp 2.x headers (written for MSVC) under GCC 7.3 (Qt 5.14.2 toolchain):
 *  1. fsctl.h re-declares `void _ReadWriteBarrier(void);` at block scope, but MinGW's
 *     <psdk_inc/intrin-impl.h> defines _ReadWriteBarrier() as a function-like macro.
 *     We replace the macro by a static inline function with the same semantics
 *     (compiler barrier). Block-scope redeclaration then binds to it (internal linkage).
 *  2. __declspec(align(8)) on FSP_FSCTL_TRANSACT_REQ/RSP::Buffer[] becomes the unknown GCC
 *     attribute "align" and is silently dropped -> Buffer offset differs from the MSVC-built
 *     DLL. Fixed by mapping align(n) -> aligned(n) during the include; checked by
 *     static_assert below.
 *  3. winfsp-x64.dll is NOT on PATH (lives in "WinFsp\bin"). Like the MSVC build we use
 *     delay-loading: link against libwinfsp-x64.delay.a (dlltool -y) + libdelayimp.a and
 *     call FspLoad(0) before the first WinFsp call (see hfs::winfsp::load()).
 */
#pragma once

#if !defined(__MINGW32__)
#include <winfsp/winfsp.h>
#else

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

/* Same include sequence as winfsp.h (NTSTATUS codes from ntstatus.h, not winnt.h). */
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <winternl.h>
#include <ntstatus.h>
#include <intrin.h>

#ifdef _ReadWriteBarrier
#undef _ReadWriteBarrier
#endif
static __inline__ __attribute__((always_inline)) void _ReadWriteBarrier(void)
{
    __asm__ __volatile__("" ::: "memory");
}

/* MinGW maps __declspec(x) to __attribute__((x)); GCC spells it "aligned", not "align".
 * Without this the Buffer[] members lose their 8-byte alignment -> ABI mismatch with the DLL.
 * `align(` occurs in the WinFsp headers only in FSP_FSCTL_DECLSPEC_ALIGN. */
#define align(n) aligned(n)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunknown-pragmas"
#pragma GCC diagnostic ignored "-Wparentheses"
#include <winfsp/winfsp.h>
#pragma GCC diagnostic pop
#undef align

#ifdef __cplusplus
#include <cstddef>
static_assert(offsetof(FSP_FSCTL_TRANSACT_REQ, Buffer) % 8 == 0,
              "FSP_FSCTL_TRANSACT_REQ::Buffer must be 8-aligned (MSVC layout)");
static_assert(offsetof(FSP_FSCTL_TRANSACT_RSP, Buffer) % 8 == 0,
              "FSP_FSCTL_TRANSACT_RSP::Buffer must be 8-aligned (MSVC layout)");
static_assert(sizeof(FSP_FILE_SYSTEM_INTERFACE) == 64 * sizeof(void *),
              "FSP_FILE_SYSTEM_INTERFACE size mismatch");
#endif

#endif /* __MINGW32__ */
