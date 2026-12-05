#include "vita_subsystems.h"

#ifdef __WIIU__
#include <vpad/input.h>
#endif

int vita_input_init(void) {
#ifdef __WIIU__
    VPADInit();
#endif
    return 0;
}

void vita_input_poll(void) {
#ifdef __WIIU__
    VPADStatus status;
    VPADReadError err;
    VPADRead(VPAD_CHAN_0, &status, 1, &err);
    /* TODO: mapear status.hold / lStick / rStick / tpNormal a SceCtrlData y SceTouchData */
#endif
}

void vita_input_shutdown(void) {
#ifdef __WIIU__
    VPADShutdown();
#endif
}
