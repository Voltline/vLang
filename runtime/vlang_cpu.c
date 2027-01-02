/*
 * vLang Runtime — CPU 扩展检测（cpu.has、cpu.vector_bytes）
 *
 * 编号与编译器 src/simd.cpp 的 kCpuFeatures 一致。第一次调用时读一次并缓存：
 *   RISC-V：AT_HWCAP 的第 21 位（'V' - 'A'）是 V 扩展；向量寄存器宽度读 vlenb。
 *   AArch64 Linux/vOS：AT_HWCAP 的 ASIMD（1）、ASIMDDP（20）、SVE（22）位，AT_HWCAP2 的 SVE2（1）位；
 *     SVE 的向量宽度用 prctl(PR_SVE_GET_VL)。macOS 上总有 NEON，dotprod 查 sysctl，没有 SVE。
 *   x86-64：编译器的 __builtin_cpu_supports。
 */
#include "vlang_rt.h"
#include <stdint.h>

#if defined(__linux__) && (defined(__riscv) || defined(__aarch64__))
#include <sys/auxv.h>
#endif
#if defined(__linux__) && defined(__aarch64__)
#include <sys/prctl.h>
#endif
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

enum {
    CPU_V = 1,
    CPU_NEON = 16, CPU_SVE = 17, CPU_SVE2 = 18, CPU_DOTPROD = 19,
    CPU_AVX2 = 32, CPU_FMA = 33, CPU_AVX512F = 34,
};

static uint64_t cpu_bits;      /* 第 id 位：有这个扩展 */
static int32_t cpu_vec_bytes;  /* 向量寄存器的字节数，没有向量单元时为 0 */
static int cpu_ready;          /* 0 未检测，1 已检测（读写用原子操作） */

static void detect(void)
{
    uint64_t bits = 0;
    int32_t bytes = 0;
#if defined(__riscv)
#if defined(__linux__)
    unsigned long hw = getauxval(AT_HWCAP);
    if (hw & (1UL << ('V' - 'A'))) {
        unsigned long vlenb = 0;
        __asm__ __volatile__("csrr %0, 0xc22" : "=r"(vlenb)); /* vlenb */
        bits |= 1ULL << CPU_V;
        bytes = (int32_t)vlenb;
    }
#endif
#elif defined(__aarch64__)
    bits |= 1ULL << CPU_NEON;
    bytes = 16;
#if defined(__linux__)
    unsigned long hw = getauxval(AT_HWCAP), hw2 = getauxval(AT_HWCAP2);
    if (hw & (1UL << 20)) bits |= 1ULL << CPU_DOTPROD;
    if (hw & (1UL << 22)) {
        bits |= 1ULL << CPU_SVE;
        if (hw2 & (1UL << 1)) bits |= 1ULL << CPU_SVE2;
#ifndef PR_SVE_GET_VL
#define PR_SVE_GET_VL 51
#endif
        int vl = prctl(PR_SVE_GET_VL, 0, 0, 0, 0);
        if (vl > 0) bytes = vl & 0xffff;
    }
#elif defined(__APPLE__)
    int on = 0;
    size_t size = sizeof(on);
    if (sysctlbyname("hw.optional.arm.FEAT_DotProd", &on, &size, NULL, 0) == 0 && on) bits |= 1ULL << CPU_DOTPROD;
#endif
#elif defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    __builtin_cpu_init();
    bytes = 16;
    if (__builtin_cpu_supports("avx2")) { bits |= 1ULL << CPU_AVX2; bytes = 32; }
    if (__builtin_cpu_supports("fma")) bits |= 1ULL << CPU_FMA;
    if (__builtin_cpu_supports("avx512f")) { bits |= 1ULL << CPU_AVX512F; bytes = 64; }
#endif
    __atomic_store_n(&cpu_bits, bits, __ATOMIC_RELAXED);
    __atomic_store_n(&cpu_vec_bytes, bytes, __ATOMIC_RELAXED);
    __atomic_store_n(&cpu_ready, 1, __ATOMIC_RELEASE);
}

int32_t vlang_cpu_has(int32_t id)
{
    if (!__atomic_load_n(&cpu_ready, __ATOMIC_ACQUIRE)) detect();
    if (id < 0 || id > 63) return 0;
    return (int32_t)((__atomic_load_n(&cpu_bits, __ATOMIC_RELAXED) >> id) & 1);
}

/* async：恢复一个挂起的协程。帧按 LLVM 的 switch 协程布局，开头是恢复函数的地址
 * （与 C++ 的 coroutine_handle::resume 相同） */
void vlang_coro_resume(int64_t frame)
{
    void** f = (void**)(intptr_t)frame;
    ((void (*)(void*))f[0])(f);
}

int32_t vlang_cpu_vector_bytes(void)
{
    if (!__atomic_load_n(&cpu_ready, __ATOMIC_ACQUIRE)) detect();
    return __atomic_load_n(&cpu_vec_bytes, __ATOMIC_RELAXED);
}
