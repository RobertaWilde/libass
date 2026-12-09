#ifndef LIBASS_TIMELINE_H
#define LIBASS_TIMELINE_H

#include "ass.h"

const ASS_Track *ass_timeline_get_track(const ASS_Timeline *timeline);
size_t ass_timeline_get_event_count(const ASS_Timeline *timeline);

#endif /* LIBASS_TIMELINE_H */
