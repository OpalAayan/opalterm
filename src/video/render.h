#ifndef OPALTERM_VIDEO_RENDER_H
#define OPALTERM_VIDEO_RENDER_H

#include "app.h"
#include "mux/mux.h"
#include "video/drm.h"
#include "video/font.h"

void render_screen(DrmState *drm, FontState *font, const Mux *mux,
                   const AppConfig *cfg);

#endif /* OPALTERM_VIDEO_RENDER_H */
