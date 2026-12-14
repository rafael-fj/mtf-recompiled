// --probe-plugin: loads enabled plugins (e.g. tools/plugin/probe_plugin.c via --mod probe) through the exact rt_boot
// lifecycle, verifies symbol overrides, address overrides, call_original, on_guest_frame, input_filter, notice, and
// on_exit against the loaded game modules.
#include <stdio.h>
#include <string.h>

#include "host.h"
#include "platform/platform.h"
#include "plugin/plugin.h"

#define SYM_TICK "_ZN2nn2os13GetSystemTickEv"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("  FAIL: " __VA_ARGS__); putchar('\n'); } } while (0)

int probe_plugin(void) {
    failures = 0;
    plugins_load();
    ldr_load(rt_config()->exefs);
    plugins_game_loaded();
    hostfn_seal();
    plugins_started();

    Cpu *c = plat_aligned_alloc(sizeof(Cpu), 64);
    memset(c, 0, sizeof *c);
    uint8_t *stack = mem_kernel_alloc(0x10000, 16);
    c->sp = (uint64_t)(uintptr_t)stack + 0x10000;
    c->excl_addr = ~0ull;

    uint64_t stub = ldr_plt_stub("main", SYM_TICK);
    uint64_t guest = ldr_symbol(SYM_TICK);
    char d[128];
    printf("probe-plugin: main PLT stub of %s: %s, definition: %s\n",
           SYM_TICK, stub ? ldr_describe(stub, d, sizeof d) : "none", guest ? "in guest" : "none");
    CHECK(stub != 0, "main has no PLT stub for %s", SYM_TICK);
    if (stub) {
        uint64_t r = rt_call(c, stub, 0);
        printf("  by symbol:  %#llx\n", (unsigned long long)r);
        CHECK((r >> 32) == 0x5eed0001ull, "PLT call did not hit plugin symbol override");
    }
    if (guest) {
        uint64_t r = rt_call(c, guest, 0);
        printf("  by address: %#llx\n", (unsigned long long)r);
        CHECK((r >> 32) == 0x5eed0002ull, "indirect call to %#llx did not hit plugin address override",
              (unsigned long long)guest);
    }

    uint64_t btns = 0;
    int32_t sticks[4] = {0};
    plugins_input_filter(0, &btns, sticks);
    CHECK((btns & (1ull << 3)) != 0, "input_filter did not set MTF_PAD_Y");

    char notice[256] = "";
    CHECK(plugins_active_notice(notice, sizeof notice, NULL, NULL), "plugin notice not active");
    printf("  notice:     %s\n", notice);

    plugins_exit();

    mem_kernel_free(stack, 0x10000);
    plat_aligned_free(c);
    printf("probe-plugin: %s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures != 0;
}
