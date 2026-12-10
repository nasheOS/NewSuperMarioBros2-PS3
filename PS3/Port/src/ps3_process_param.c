/* PS3 process param required by the LV2 CRT (same as SDK samples EntryPoint.c):
 * 1001 = size of SYS_PROCESS_PARAM struct, 0x10000 = main thread stack size. */
#include <sys/process.h>
SYS_PROCESS_PARAM(1001, 0x10000);
