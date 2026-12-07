#ifndef LIBASS_TIMELINE_H
#define LIBASS_TIMELINE_H

#include <stdbool.h>

#include "ass_types.h"

void ass_timeline_free(ASS_Track *track);
void ass_timeline_invalidate(ASS_Track *track);
int ass_timeline_prepare(ASS_Track *track, bool force);
bool ass_timeline_begin_frame(ASS_Track *track, long long now,
                              long long *actual_frame);
void ass_timeline_mark_event(ASS_Track *track, int event_index,
                             long long actual_frame);

#endif /* LIBASS_TIMELINE_H */
