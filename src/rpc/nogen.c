/* Stands in for the recompiler's output in a build that interprets everything */
#include "../cpu.h"

const block_t block_table[1], ram_table[1];
const u32 block_table_mask, ram_table_mask;
const ov_range_t ov_ranges[1];
const u32 ov_range_count, ov_units;
const ov_app_t ov_apps[1];
const u32 ov_app_count, rom_ext_pages;
const ov_header_t *const ov_headers[1];
