/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <stdint.h>
#include <stddef.h>
uint8_t *fs_readfile(const char *path, size_t *size);
int fs_file_matches(const char *path, const void *data, size_t size);
