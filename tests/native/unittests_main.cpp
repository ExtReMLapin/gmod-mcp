// gmod-mcp-unittests: native unit tests that need no game. Run by the CI.
#include "check.h"

void test_crashguard();
void test_ljdump();
void test_fp7137();  // FP7137
void test_mdmp();
void test_uiinput();
void test_enginejpeg();
void test_imagecap();
void test_platform();
void test_modcheck();  // Issue #13
void test_benchmode();  // Issue #46
void test_activity();   // Issue #49
void test_srcds();     // Issue #47
void test_module_sync();  // --update-modules

int main() {
    test_crashguard();
    test_ljdump();
    test_fp7137();  // FP7137
    test_mdmp();
    test_uiinput();
    test_enginejpeg();
    test_imagecap();
    test_platform();
    test_modcheck();  // Issue #13
    test_benchmode();  // Issue #46
    test_activity();   // Issue #49
    test_srcds();     // Issue #47
    test_module_sync();  // --update-modules
    std::printf("unittests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
