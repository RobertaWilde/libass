#ifndef LIBASS_DIAG_H
#define LIBASS_DIAG_H

#include "ass.h"

typedef struct ass_diag_log ASS_DiagLog;

ASS_DiagLog *ass_renderer_diag_get(ASS_Renderer *priv);
ASS_DiagLog *ass_renderer_diag_swap(ASS_Renderer *priv, ASS_DiagLog *log);
void ass_diag_renderer_done(ASS_Renderer *priv);

#endif /* LIBASS_DIAG_H */
