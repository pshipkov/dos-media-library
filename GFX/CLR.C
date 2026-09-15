#include "clr.h"
#include "cmn.h"

unsigned char clr_match_rgb_to_cga(unsigned char r, unsigned char g, unsigned char b) {
    if (r < 96 && g < 96 && b < 96) {
        return 0; // black
    } else if (r >= 170 && g >= 170 && b >= 170) {
        return 3; // white/yellow
    } else if (r > g && r > b) {
        return 2; // magenta/red
    } else {
        return 1; // cyan/green
    }
}

unsigned char clr_find_nearest_index(unsigned char r, unsigned char g, unsigned char b,
                                           const unsigned char *colors, unsigned int num_colors) {
    unsigned char index = 0;              // best matching palette index
    unsigned long distance, min_distance = 0xFFFFFFFF; // squared distance values
    unsigned int i;
    int dr, dg, db;                       // color channel differences
    long rmean;                           // average red value for weighting

    if (!colors || num_colors == 0) {
        LAST_ERROR = "Invalid palette for nearest-color lookup";
        return 0;
    }

    // attempt exact match for EGA 16/64-color palettes first
    // when a 16-color palette is passed, return the corresponding EGA palette index
    // when a 64-color palette is passed, return the direct array index
    // the included EGA library only supports mode 0x0D which is limited to the default
    // 16 EGA colors and disregards the wider 64-color palette
    // because of this, various places in code use the 16-color palette lookup for efficiency
    if (num_colors == 16 || num_colors == 64) {
        for (i = 0; i < num_colors; i++) {
            if (r == colors[i * 3] && g == colors[i * 3 + 1] && b == colors[i * 3 + 2]) {
                return i;
            }
        }
    }

    // no exact match found, proceed with perceptual distance matching
    // test each color in the palette to find the closest match
    for (i = 0; i < num_colors; i++) {
        // color differences for each channel
        dr = r - colors[i * 3];           // red difference (-255 to +255)
        dg = g - colors[i * 3 + 1];       // green difference
        db = b - colors[i * 3 + 2];       // blue difference

        // red-mean weighted distance formula:
        // distance = ((512+rmean)*dr^2)/256 + 4*dg^2 + ((767-rmean)*db^2)/256
        //
        // 1. rmean = average of input and palette red values (0-255)
        // 2. green weight = 4 (constant, highest sensitivity)
        // 3. red weight = (512+rmean)/256 = 2.0 to 3.0 (varies with rmean)
        // 4. blue weight = (767-rmean)/256 = 3.0 to 2.0 (inverse of red)
        // 5. bit shifts (>>8) used for fast division by 256
        // 6. explicit long casts prevent 16-bit overflow in DOS
        rmean = ((long)r + (long)colors[i * 3]) / 2;
        distance = 
            (((long)(512 + rmean) * (long)dr * (long)dr) >> 8) +    // weighted red component
            4L * (long)dg * (long)dg +                              // weighted green component (4x)
            (((long)(767 - rmean) * (long)db * (long)db) >> 8);     // weighted blue component

        // track the palette entry with minimum distance
        if (distance < min_distance) {
            min_distance = distance;
            index = i;
        }
    }

    return index; // return palette index of best match
}
