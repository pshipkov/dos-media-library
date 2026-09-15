#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cmn.h"
#include "fm_file.h"

int fm_sbi_load_from_file(const char *filename, fm_instrument_t *instrument, char *name) {
    FILE *file;
    unsigned char signature[4];
    unsigned char raw_name[32];
    unsigned char raw_instrument[16];
    int i;

    if (!filename || !instrument || !name) {
        LAST_ERROR = "Invalid parameters";
        return 0;
    }

    file = fopen(filename, "rb");
    if (!file) {
        LAST_ERROR = "Cannot open SBI file";
        return 0;
    }

    // read and validate SBI file signature
    if (fread(signature, 1, 4, file) != 4) {
        LAST_ERROR = "Cannot read SBI signature";
        fclose(file);
        return 0;
    }

    // verify standard SBI signature "SBI\x1A"
    if (signature[0] != 'S' || signature[1] != 'B' || signature[2] != 'I' || signature[3] != 0x1A) {
        LAST_ERROR = "Invalid SBI file signature";
        fclose(file);
        return 0;
    }

    // read instrument name (32 bytes, null-terminated)
    if (fread(raw_name, 1, 32, file) != 32) {
        LAST_ERROR = "Cannot read SBI instrument name";
        fclose(file);
        return 0;
    }

    // copy name with proper null termination handling
    for (i = 0; i < 32; i++) {
        name[i] = raw_name[i];
        if (raw_name[i] == 0) break; // stop at null terminator
    }
    name[32] = 0; // ensure final null termination

    // read instrument parameter data (16 bytes)
    if (fread(raw_instrument, 1, 16, file) != 16) {
        LAST_ERROR = "Cannot read SBI instrument data";
        fclose(file);
        return 0;
    }

    // map raw bytes to container instrument parameters
    instrument->mod_char = raw_instrument[0];     // modulator characteristics
    instrument->car_char = raw_instrument[1];     // carrier characteristics
    instrument->mod_scale = raw_instrument[2];    // modulator scaling/level
    instrument->car_scale = raw_instrument[3];    // carrier scaling/level
    instrument->mod_attack = raw_instrument[4];   // modulator attack/decay
    instrument->car_attack = raw_instrument[5];   // carrier attack/decay
    instrument->mod_sustain = raw_instrument[6]; // modulator sustain/release
    instrument->car_sustain = raw_instrument[7]; // carrier sustain/release
    instrument->mod_wavesel = raw_instrument[8]; // modulator waveform
    instrument->car_wavesel = raw_instrument[9]; // carrier waveform
    instrument->feedback = raw_instrument[10];    // feedback/connection

    // clear reserved/unused bytes for consistency
    for (i = 0; i < 5; i++) {
        instrument->reserved[i] = 0;
    }

    fclose(file);
    return 1;
}

int fm_ibk_load_from_file(const char *filename, fm_instrument_t instruments[128], char names[128][9]) {
    FILE *file;
    unsigned char signature[4];
    unsigned char raw_instruments[128 * 16]; // 128 instruments × 16 bytes each
    unsigned char raw_names[128 * 9];         // 128 names × 9 bytes each
    int i, j;

    if (!filename || !instruments || !names) {
        LAST_ERROR = "Invalid parameters";
        return 0;
    }

    file = fopen(filename, "rb");
    if (!file) {
        LAST_ERROR = "Cannot open IBK file";
        return 0;
    }

    // read and validate IBK file signature
    if (fread(signature, 1, 4, file) != 4) {
        LAST_ERROR = "Cannot read IBK signature";
        fclose(file);
        return 0;
    }

    // verify standard IBK signature "IBK\x1A"
    if (signature[0] != 'I' || signature[1] != 'B' || signature[2] != 'K' || signature[3] != 0x1A) {
        LAST_ERROR = "Invalid IBK file signature";
        fclose(file);
        return 0;
    }

    // read all instrument parameter data in bulk
    if (fread(raw_instruments, 1, 128 * 16, file) != 128 * 16) {
        LAST_ERROR = "Cannot read IBK instrument data";
        fclose(file);
        return 0;
    }

    // read all instrument names in bulk
    if (fread(raw_names, 1, 128 * 9, file) != 128 * 9) {
        LAST_ERROR = "Cannot read IBK instrument names";
        fclose(file);
        return 0;
    }

    // convert raw binary data to container instrument array
    for (i = 0; i < 128; i++) {
        unsigned char *raw_inst = &raw_instruments[i * 16];

        // map instrument parameters from binary layout
        instruments[i].mod_char = raw_inst[0];
        instruments[i].car_char = raw_inst[1];
        instruments[i].mod_scale = raw_inst[2];
        instruments[i].car_scale = raw_inst[3];
        instruments[i].mod_attack = raw_inst[4];
        instruments[i].car_attack = raw_inst[5];
        instruments[i].mod_sustain = raw_inst[6];
        instruments[i].car_sustain = raw_inst[7];
        instruments[i].mod_wavesel = raw_inst[8];
        instruments[i].car_wavesel = raw_inst[9];
        instruments[i].feedback = raw_inst[10];

        // clear reserved/unused bytes for consistency
        for (j = 0; j < 5; j++) {
            instruments[i].reserved[j] = 0;
        }

        // copy instrument name with null termination
        for (j = 0; j < 8; j++) {
            names[i][j] = raw_names[i * 9 + j];
        }
        names[i][8] = 0; // ensure null termination
    }

    fclose(file);
    return 1;
}

int fm_cmf_load_from_file(const char *filename, cmf_header_t *header, fm_instrument_t **instruments, 
                    unsigned char **music_data, unsigned long *music_size_out,
                    char **title, char **composer, char **remarks) {
    FILE *file;
    long file_size;
    unsigned int file_size_u;
    unsigned char *file_buffer;
    int i, j;

    if (!filename || !header) {
        LAST_ERROR = "Invalid parameters for CMF file loading";
        return 0;
    }

    // initialize optional outputs so callers always receive defined values
    if (instruments) *instruments = NULL;
    if (music_data) *music_data = NULL;
    if (music_size_out) *music_size_out = 0;
    if (title) *title = NULL;
    if (composer) *composer = NULL;
    if (remarks) *remarks = NULL;

    file = fopen(filename, "rb");
    if (!file) {
        LAST_ERROR = "Cannot open CMF file";
        return 0;
    }

    // determine complete file size for buffer allocation
    fseek(file, 0, SEEK_END);
    file_size = ftell(file);
    fseek(file, 0, SEEK_SET);

    // validate minimum file size for header - it spans offsets 0-39 (40 bytes):
    // signature, version, section offsets, 16-byte channel-usage table, instrument count, and tempo
    if (file_size < 40) {
        LAST_ERROR = "CMF file too small for header";
        fclose(file);
        return 0;
    }

    // protect 16-bit malloc/fread from size truncation
    if (file_size > 65535L) {
        LAST_ERROR = "CMF file too large";
        fclose(file);
        return 0;
    }
    file_size_u = (unsigned int)file_size;

    // allocate buffer for entire file (simplifies offset-based access)
    file_buffer = (unsigned char *)malloc(file_size_u);
    if (!file_buffer) {
        LAST_ERROR = "Cannot allocate memory for CMF file";
        fclose(file);
        return 0;
    }

    // read complete file into memory buffer
    if (fread(file_buffer, 1, file_size_u, file) != file_size_u) {
        LAST_ERROR = "Cannot read CMF file data";
        free(file_buffer);
        fclose(file);
        return 0;
    }
    fclose(file);

    // verify CMF file signature "CTMF"
    if (file_buffer[0] != 'C' || file_buffer[1] != 'T' || file_buffer[2] != 'M' || file_buffer[3] != 'F') {
        LAST_ERROR = "Invalid CMF file signature";
        free(file_buffer);
        return 0;
    }

    // parse CMF header from binary data (little-endian 16-bit format)
    header->version_minor = file_buffer[4];  // minor version at offset 4
    header->version_major = file_buffer[5];  // major version at offset 5

    // read 16-bit little-endian values correctly
    header->instrument_offset = file_buffer[6] | (file_buffer[7] << 8);
    header->music_offset = file_buffer[8] | (file_buffer[9] << 8);
    header->ticks_per_beat = file_buffer[10] | (file_buffer[11] << 8);   // this is ticks per beat!
    header->ticks_per_second = file_buffer[12] | (file_buffer[13] << 8); // this is ticks per second!
    header->title_offset = file_buffer[14] | (file_buffer[15] << 8);
    header->composer_offset = file_buffer[16] | (file_buffer[17] << 8);
    header->remarks_offset = file_buffer[18] | (file_buffer[19] << 8);

    // copy MIDI channel usage bitmap
    for (i = 0; i < 16; i++) {
        header->channel_usage[i] = file_buffer[20 + i];
    }

    // instrument count and tempo (version dependent)
    if (header->version_major == 1 && header->version_minor == 0) {
        // version 1.0: instrument count is 1 byte
        header->instrument_count = file_buffer[36];
        header->tempo = 120; // default tempo for v1.0
    } else {
        // version 1.1: instrument count is 2 bytes, tempo follows
        header->instrument_count = file_buffer[36] | (file_buffer[37] << 8);
        header->tempo = file_buffer[38] | (file_buffer[39] << 8);
    }

    // validate requested sections before allocating/copying
    if (instruments && header->instrument_count > 0) {
        unsigned long inst_end = (unsigned long)header->instrument_offset +
                                 ((unsigned long)header->instrument_count * 16UL);
        if (header->instrument_offset >= file_size || inst_end > (unsigned long)file_size) {
            LAST_ERROR = "CMF instrument block out of bounds";
            free(file_buffer);
            return 0;
        }
    }

    if (music_data) {
        if (header->music_offset >= file_size) {
            LAST_ERROR = "CMF music offset out of bounds";
            free(file_buffer);
            return 0;
        }
    }

    // load embedded instruments if requested and available
    if (instruments && header->instrument_count > 0 && header->instrument_offset < file_size) {
        *instruments = (fm_instrument_t *)malloc(header->instrument_count * sizeof(fm_instrument_t));
        if (!*instruments) {
            LAST_ERROR = "Cannot allocate memory for CMF instruments";
            free(file_buffer);
            return 0;
        }

        {
            unsigned char *inst_data = &file_buffer[header->instrument_offset];

            // convert each embedded instrument from binary format
            for (i = 0; i < header->instrument_count; i++) {
                unsigned char *raw_inst = &inst_data[i * 16];

                (*instruments)[i].mod_char = raw_inst[0];
                (*instruments)[i].car_char = raw_inst[1];
                (*instruments)[i].mod_scale = raw_inst[2];
                (*instruments)[i].car_scale = raw_inst[3];
                (*instruments)[i].mod_attack = raw_inst[4];
                (*instruments)[i].car_attack = raw_inst[5];
                (*instruments)[i].mod_sustain = raw_inst[6];
                (*instruments)[i].car_sustain = raw_inst[7];
                (*instruments)[i].mod_wavesel = raw_inst[8];
                (*instruments)[i].car_wavesel = raw_inst[9];
                (*instruments)[i].feedback = raw_inst[10];

                // clear remaining padding bytes
                for (j = 11; j < 16; j++) {
                    ((unsigned char *)&(*instruments)[i])[j] = 0;
                }
            }
        }
    }

    // extract music data if requested
    if (music_data && header->music_offset < file_size) {
        unsigned long music_size = file_size - header->music_offset;
        *music_data = (unsigned char *)malloc(music_size);
        if (!*music_data) {
            LAST_ERROR = "Cannot allocate memory for CMF music data";
            if (instruments && *instruments) {
                free(*instruments);
                *instruments = NULL;
            }
            free(file_buffer);
            return 0;
        }

        memcpy(*music_data, &file_buffer[header->music_offset], music_size);
        // output music data size if requested
        if (music_size_out) {
            *music_size_out = music_size;
        }
    }

    // extract text strings if requested and available (bounded to file size)
    if (title && header->title_offset > 0 && header->title_offset < file_size) {
        unsigned long remain = file_size - header->title_offset;
        char *title_str = (char *)&file_buffer[header->title_offset];
        unsigned long safe_len = 0;
        while (safe_len < remain && title_str[safe_len] != '\0') safe_len++;
        if (safe_len == remain && remain > 0) safe_len--; // ensure room for terminator
        *title = (char *)malloc(safe_len + 1);
        if (*title) {
            memcpy(*title, title_str, safe_len);
            (*title)[safe_len] = '\0';
        }
    }

    if (composer && header->composer_offset > 0 && header->composer_offset < file_size) {
        unsigned long remain = file_size - header->composer_offset;
        char *composer_str = (char *)&file_buffer[header->composer_offset];
        unsigned long safe_len = 0;
        while (safe_len < remain && composer_str[safe_len] != '\0') safe_len++;
        if (safe_len == remain && remain > 0) safe_len--;
        *composer = (char *)malloc(safe_len + 1);
        if (*composer) {
            memcpy(*composer, composer_str, safe_len);
            (*composer)[safe_len] = '\0';
        }
    }

    if (remarks && header->remarks_offset > 0 && header->remarks_offset < file_size) {
        unsigned long remain = file_size - header->remarks_offset;
        char *remarks_str = (char *)&file_buffer[header->remarks_offset];
        unsigned long safe_len = 0;
        while (safe_len < remain && remarks_str[safe_len] != '\0') safe_len++;
        if (safe_len == remain && remain > 0) safe_len--;
        *remarks = (char *)malloc(safe_len + 1);
        if (*remarks) {
            memcpy(*remarks, remarks_str, safe_len);
            (*remarks)[safe_len] = '\0';
        }
    }

    free(file_buffer);
    return 1;
}

