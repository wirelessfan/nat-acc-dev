#include <stdint.h>

extern const char bad_rd[], bad_rs1[], bad_rs2[], bad_compressed[];
extern uint32_t check_gprs(void);
static volatile uint32_t initial = 0x801;
static volatile uint32_t zeroed;

int main(void) {
    volatile uint32_t *const report = (volatile uint32_t *)0x2000ff00;
    static const uintptr_t sites[] = {(uintptr_t)bad_rd, (uintptr_t)bad_rs1,
                                      (uintptr_t)bad_rs2, (uintptr_t)bad_compressed};
    uint32_t hart, isa;
    __asm__ volatile("csrr %0, mhartid" : "=r"(hart));
    __asm__ volatile("csrr %0, misa" : "=r"(isa));
    report[0] = 0x4e323243;  /* N22C */
    report[1] = hart;
    report[2] = isa;
    report[3] = initial;
    report[4] = 0;
    report[5] = zeroed;
    report[6] = 0xdecafbad;
    if (hart != 2 || !(isa & 16) || (isa & 256)) return 1;
    if (initial != 0x801 || zeroed != 0) return 2;
    if (check_gprs() != 31 || report[4] != 4 || report[6] != 0xdecafbad) return 3;
    for (unsigned i = 0; i < 4; ++i) {
        if (report[8 + 2*i] != 2 || report[9 + 2*i] != sites[i]) return 4 + i;
    }
    report[7] = 0x50415353;  /* PASS */
    return 0;
}
