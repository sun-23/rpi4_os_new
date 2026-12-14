//
// Copyright(C) 1993-1996 Id Software, Inc.
// Copyright(C) 2005-2014 Simon Howard
//
// This program is free software; you can redistribute it and/or
// modify it under the terms of the GNU General Public License
// as published by the Free Software Foundation; either version 2
// of the License, or (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// DESCRIPTION:
//	WAD I/O functions.
//
// The xv6-rpi4 port reads the whole WAD into RAM once. DOOM seeks around
// the WAD for almost every lump, and on a real SD card that turns into
// thousands of small block-device commands. A 4 MB WAD fits easily next to
// the 16 MB zone, and w_wad.c already knows how to use a mapped file
// (lump accesses become direct pointers instead of copies).
//

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "m_misc.h"
#include "w_file.h"
#include "z_zone.h"

typedef struct
{
    wad_file_t wad;
    byte *data;
} stdc_wad_file_t;

extern wad_file_class_t stdc_wad_file;

static wad_file_t *W_StdC_OpenFile(char *path)
{
    stdc_wad_file_t *result;
    FILE *fstream;
    long length;
    byte *data;

    fstream = fopen(path, "rb");

    if (fstream == NULL)
    {
        return NULL;
    }

    length = M_FileLength(fstream);
    if (length <= 0)
    {
        fclose(fstream);
        return NULL;
    }

    data = (byte *) malloc((size_t) length);
    if (data == NULL)
    {
        fclose(fstream);
        return NULL;
    }

    fseek(fstream, 0, SEEK_SET);
    if (fread(data, 1, (size_t) length, fstream) != (size_t) length)
    {
        free(data);
        fclose(fstream);
        return NULL;
    }
    fclose(fstream);

    // Create a new stdc_wad_file_t to hold the resident copy.

    result = Z_Malloc(sizeof(stdc_wad_file_t), PU_STATIC, 0);
    result->wad.file_class = &stdc_wad_file;
    result->wad.mapped = data;
    result->wad.length = (unsigned int) length;
    result->data = data;

    return &result->wad;
}

static void W_StdC_CloseFile(wad_file_t *wad)
{
    stdc_wad_file_t *stdc_wad;

    stdc_wad = (stdc_wad_file_t *) wad;

    free(stdc_wad->data);
    Z_Free(stdc_wad);
}

// Read data from the specified position in the resident copy.

size_t W_StdC_Read(wad_file_t *wad, unsigned int offset,
                   void *buffer, size_t buffer_len)
{
    size_t result;

    if (wad->mapped == NULL || offset >= wad->length)
    {
        return 0;
    }

    result = buffer_len;
    if (result > (size_t) wad->length - offset)
    {
        result = (size_t) wad->length - offset;
    }

    memcpy(buffer, wad->mapped + offset, result);

    return result;
}


wad_file_class_t stdc_wad_file = 
{
    W_StdC_OpenFile,
    W_StdC_CloseFile,
    W_StdC_Read,
};
