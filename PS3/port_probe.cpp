/*
 * NSMB2 PS3 platform bring-up probe.
 * Built with SN Systems SNC, not MSVC.
 * This is intentionally a minimal executable entry point. It does not start
 * the game runtime until the Win32/XDK dependencies have been ported.
 */
#include <stdio.h>

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    printf("NSMB2 PS3 port scaffold - SNC / SDK 4.75\\n");
    printf("Platform bring-up OK; game runtime is not linked yet.\\n");
    return 0;
}
