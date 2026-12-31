#pragma once
#include "pixmap.h"
#include "region.h"
#include "window.h"

void xwl_image_extension_init(void);
void xwl_image_prepare(PixmapPtr pixmap);
void xwl_image_discard(PixmapPtr pixmap);
Bool xwl_image_forward(PixmapPtr source, WindowPtr parent, RegionPtr damage);
