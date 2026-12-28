#include <unistd.h>
#include <time.h>
void Sleep(unsigned ms) { usleep(ms * 1000u); }
unsigned GetTickCount(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (unsigned)(t.tv_sec * 1000 + t.tv_nsec / 1000000); }
long xbox_AllocThreadTib() { return 0x1000; }
unsigned long g_xbox_stack_base;
/* t.c's second pad: configured at once, and there when the test says so. */
volatile int stub_connected;
int usb_gamepad_configured(int pad) { (void)pad; return 1; }
int xbox_InputIsConnected(unsigned port) { return port == 1 && stub_connected; }
#define Z(n) long n() { return 0; }
Z(CloseHandle) Z(CreateThread) Z(GetLastError) Z(VirtualProtect) Z(usb_gamepad_address)
Z(usb_gamepad_control) Z(usb_gamepad_report) Z(xbox_ContiguousAllocatedBytes)
Z(xbox_DispatchGateLeave) Z(xbox_DispatchGateOn) Z(xbox_DispatchGateTryEnter) Z(xbox_GetConnectedInterrupt)
Z(xbox_GetMappedSize) Z(xbox_GetMemoryOffset) Z(xbox_InputSetState) Z(xbox_IrqNoteUngated) Z(xbox_IrqPost)
Z(xbox_IrqSafePointsOn) Z(xbox_IrqSetHandler) Z(xbox_IrqlBlocksInterrupts) Z(xbox_IrqlDumpHolders)
Z(xbox_IrqlEnterInterrupt) Z(xbox_IrqlLeaveInterrupt) Z(xbox_IrqlRaisedCount) Z(xbox_PhysRamAlias)
Z(xbox_worker_stack_alloc) Z(xbox_worker_stack_free)
