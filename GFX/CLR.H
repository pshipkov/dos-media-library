// color helpers

#ifndef CLR_H
#define CLR_H

// match RGB color to CGA palette color and return its index
// CGA uses 4-color palette: black, red/magenta, green/cyan, white/yellow
// parameters:
//   r: red component (0-255)
//   g: green component (0-255)
//   b: blue component (0-255)
// returns: CGA color index (0-3)
unsigned char clr_match_rgb_to_cga(unsigned char r, unsigned char g, unsigned char b);

// perceptually-accurate color distance metric for finding the closest color match
// in a palette using redmean weighted distance algorithm
// for EGA palettes, the exact RGB match is attempted first
// 
// parameters:
//   r, g, b     - input RGB color values (0-255)
//   colors      - array of palette colors in RGB format [R0,G0,B0,R1,G1,B1,...]
//   num_colors  - number of colors in the palette
//
// returns:
//   index (0 to num_colors-1) of the closest matching color in the palette
//
// algorithm: 
// 1. first attempts exact RGB match in the case of EGA discrete palettes
// 2. if no exact match found, uses red-mean weighted Euclidean distance which accounts 
//    for human visual sensitivity differences across the color spectrum:
//    - green channel gets 4x weight (human eyes most sensitive to green)
//    - red/blue weights vary based on average red value (2.0-3.0 range)
//    - much more accurate than simple RGB Euclidean distance
//
// general usage for matching an 8-bit RGB color to any palette:
//   color_index = img_find_nearest_color_index(r, g, b, some_palette, num_palette_colors);
// usage for matching an 8-bit RGB color to VGA 6-bit hardware palette:
//   color_index = img_find_nearest_color_index(r>>2, g>>2, b>>2, vga_palette, num_palette_colors);
unsigned char clr_find_nearest_index(unsigned char r, unsigned char g, unsigned char b,
                                        const unsigned char *colors, unsigned int num_colors);

#endif
