#ifndef FONT_H
#define FONT_H

extern unsigned char fontdata[];

typedef struct {
  unsigned short x0, y0, x1, y1;
  float xoff, yoff, xadvance;
} stbtt_bakedchar;
extern unsigned char modum32bitmap[512 * 128];
extern stbtt_bakedchar modum32cdata[96];

#define FONT_WIDTH 8
#define FONT_HEIGHT 8

#endif
