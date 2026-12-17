#include <stdint.h>

/**
 *
 * @brief CPUID
 *
 * @param mop 格式（0=CPU厂商 1=CPU参数）
 *
 */
void asm_cpuid(uint32_t mop, uint32_t sop, uint32_t *eax, uint32_t *ebx, uint32_t *ecx, uint32_t *edx)
{
    __asm__ volatile("cpuid \n\t" : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx) : "0"(mop), "2"(sop) : "memory");
}

/**
 * @brief 获取CPU型号
 *
 * @param c 用于存储型号的字符串
 */
void get_cpu_name(char *c)
{
    uint32_t *v = (uint32_t *)(c);
    asm_cpuid(0x80000002, 0, &v[0], &v[1], &v[2], &v[3]);
    asm_cpuid(0x80000003, 0, &v[4], &v[5], &v[6], &v[7]);
    asm_cpuid(0x80000004, 0, &v[8], &v[9], &v[10], &v[11]);
    c[47] = '\0';
}

void get_cpu_vendor(char *c)
{
    uint32_t *v = (uint32_t *)(c);
    uint32_t zero;
    asm_cpuid(0, 0, &zero, &v[0], &v[2], &v[1]);
    c[12] = '\0';
}

bool mtrr_supported()
{
    uint32_t eax, ebx, ecx, edx;
    asm_cpuid(1, 0, &eax, &ebx, &ecx, &edx);
    return !!(edx & (1 << 12));
}

/**
 * @brief 检测是否运行在 QEMU 下
 *
 * CPUID leaf 1 ECX 第 31 位为 hypervisor 存在位。hypervisor 厂商签名
 * 由 leaf 0x40000000 以 EBX/ECX/EDX 顺序拼出 12 字节串：QEMU 在 TCG
 * 软件模拟下返回 "TCGTCGTCGTCG"，使用 KVM 加速时返回 "KVMKVMKVM"。
 * 两者均判定为 QEMU。
 */
bool qemu_detected()
{
    uint32_t eax, ebx, ecx, edx;
    asm_cpuid(1, 0, &eax, &ebx, &ecx, &edx);
    if (!(ecx & (1U << 31))) return false;

    uint32_t sig_eax, sig_ebx, sig_ecx, sig_edx;
    asm_cpuid(0x40000000, 0, &sig_eax, &sig_ebx, &sig_ecx, &sig_edx);
    char signature[13];
    uint32_t *v = (uint32_t *)signature;
    v[0] = sig_ebx;
    v[1] = sig_ecx;
    v[2] = sig_edx;
    signature[12] = '\0';
    if (signature[0] == 'T' && signature[1] == 'C' && signature[2] == 'G') return true;
    if (signature[0] == 'K' && signature[1] == 'V' && signature[2] == 'M') return true;
    return false;
}