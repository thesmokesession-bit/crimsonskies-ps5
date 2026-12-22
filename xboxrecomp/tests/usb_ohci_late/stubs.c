#include <unistd.h>
#include <time.h>
void Sleep(unsigned ms) { usleep(ms * 1000u); }
unsigned GetTickCount(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (unsigned)(t.tv_sec * 1000 + t.tv_nsec / 1000000); }
long xbox_AllocThreadTib() { return 0x1000; }
unsigned long g_xbox_stack_base;
#define Z(n) long n() { return 0; }
Z(CloseHandle) Z(CreateThread) Z(GetLastError) Z(VirtualProtect) Z(usb_gamepad_address)
Z(usb_gamepad_configured) Z(usb_gamepad_control) Z(usb_gamepad_report) Z(xbox_ContiguousAllocatedBytes)
Z(xbox_DispatchGateLeave) Z(xbox_DispatchGateOn) Z(xbox_DispatchGateTryEnter) Z(xbox_GetConnectedInterrupt)
Z(xbox_GetMappedSize) Z(xbox_GetMemoryOffset) Z(xbox_InputSetState) Z(xbox_IrqNoteUngated) Z(xbox_IrqPost)
Z(xbox_IrqSafePointsOn) Z(xbox_IrqSetHandler) Z(xbox_IrqlBlocksInterrupts) Z(xbox_IrqlDumpHolders)
Z(xbox_IrqlEnterInterrupt) Z(xbox_IrqlLeaveInterrupt) Z(xbox_IrqlRaisedCount) Z(xbox_PhysRamAlias)
Z(xbox_worker_stack_alloc) Z(xbox_worker_stack_free)
