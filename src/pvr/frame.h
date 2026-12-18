#ifndef SHINE_FRAME_H
#define SHINE_FRAME_H

#include <shine.h>
#include "draw.h"

/* Active view is borrowed during DRAWING and CALLBACK phases.
 * Frame submission APIs remain restricted to the DRAWING phase. */
ShineFrame *shine_active_frame(void);
const ShineView *shine_active_view(void);
bool shine_frame_idle(void);
bool shine_reject(void);
#endif
