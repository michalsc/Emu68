/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    Copyright © Emu68 contributors, see AUTHORS
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef _DEVICETREE_H
#define _DEVICETREE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct fdt_header {
    uint32_t magic;
    uint32_t totalsize;
    uint32_t off_dt_struct;
    uint32_t off_dt_strings;
    uint32_t off_mem_rsvmap;
    uint32_t version;
    uint32_t last_comp_version;
    uint32_t boot_cpuid_phys;
    uint32_t size_dt_strings;
    uint32_t size_dt_struct;
};

struct fdt_reserve_entry {
    uint64_t address;
    uint64_t size;
};

struct fdt_prop_entry {
    uint32_t len;
    uint32_t nameoffset;
};

typedef struct of_property {
    struct of_property *op_next;
    char *              op_name;
    void *              op_value;
    uint32_t            op_length;
    bool                op_built_in;
} of_property_t;

typedef struct of_node {
    struct of_node *on_next;
    struct of_node *on_parent;
    char *          on_name;
    struct of_node *on_children;
    of_property_t * on_properties;
} of_node_t;

#define FDT_END         0x00000009
#define FDT_BEGIN_NODE  0x00000001
#define FDT_END_NODE    0x00000002
#define FDT_PROP        0x00000003
#define FDT_NOP         0x00000004

#define FDT_MAGIC       0xd00dfeed

/* Values to assume if a node has no such property, Devicetree Specification 2.3.5 */
#define DT_DEFAULT_ADDRESS_CELLS    2
#define DT_DEFAULT_SIZE_CELLS       1

/* Kind of the address space, in the first cell of a PCI address */
#define PCI_SPACE_MASK          0x03000000
#define PCI_SPACE_MEM32         0x02000000
#define PCI_SPACE_MEM64         0x03000000
#define PCI_PREFETCHABLE        0x40000000

/* The "ranges" or "dma-ranges" of a bus: records of a child address, a parent address and a size */
struct BusRanges {
    uint32_t* records;      /* Value of the property: the cells of all records. Not a copy */
    uint32_t count;         /* Number of records */
    uint32_t child_cells;   /* Number of cells in the three parts of a record */
    uint32_t parent_cells;
    uint32_t size_cells;
    uint32_t record_cells;  /* Sum of the three */
};

/* One record */
struct BusRange {
    uint32_t* cells;        /* Where it was read from */
    uint64_t child;
    uint64_t parent;
    uint64_t size;
};

void dt_dump_tree();
of_node_t *dt_parse(void *ptr);
long dt_total_size();
void * dt_fdt_base();
of_node_t *dt_find_node_by_phandle(uint32_t phandle);
of_node_t *dt_find_node(const char *key);
of_property_t *dt_find_property(void *key, const char *propname);
uint32_t dt_get_property_value_u32(void *key, const char *propname, uint32_t def_val, int check_parent);
of_node_t * dt_make_node(const char *name);
void dt_add_node(of_node_t *parent, of_node_t *node);

/**
 * Takes a node out of the tree, with everything below it. The memory is not freed: the name of a node from the
 * firmware is a part of the blob.
 */
void dt_rem_node(of_node_t* node);

void dt_add_property(of_node_t *node, const char *propname, const void *propvalue, uint32_t proplen);
bool dt_is_compatible(of_node_t *node, const char *name);
void *dt_flatten(uint32_t *size, of_property_t *watch, uint32_t *watch_offset);
void dt_rem_property(of_node_t* node, of_property_t* prop);

/**
 * Sets the value of a property. If the node does not have the property, it is added.
 *
 * A value as long as the old one is written in its place, so a property of the firmware changes inside the blob at
 * dt_fdt_base() too. A value of another length gets new memory.
 *
 * @param node Node to change. Nothing happens if it is NULL
 * @param propname Name of the property, copied
 * @param propvalue New value, copied. May be the current value or a part of it
 * @param proplen Length of the value in bytes
 */
void dt_set_property(of_node_t* node, const char* propname, const void* propvalue, uint32_t proplen);

/**
 * Reads an address or a size. Of more than two cells only the last two count: the first of the three in a PCI
 * address holds the address space code.
 */
uint64_t dt_read_cells(const uint32_t* cells, uint32_t count);

/**
 * Writes an address or a size. Of more than two cells only the last two are written.
 */
void dt_write_cells(uint32_t* cells, uint32_t count, uint64_t value);

/**
 * Reads the layout of a list of records.
 *
 * @param bus Node with the property, not the root
 * @param propname "ranges" or "dma-ranges"
 * @param ranges Filled in on success
 * @return false if the property does not exist or is empty
 */
bool dt_get_bus_ranges(of_node_t* bus, const char* propname, struct BusRanges* ranges);

/**
 * Reads the record of the given number, which has to be below ranges->count.
 */
struct BusRange dt_read_bus_range(const struct BusRanges* ranges, uint32_t index);

/**
 * Writes one record into a buffer. This does not change the tree: when all records are in the buffer, pass it to
 * dt_set_property().
 *
 * @param ranges Tells the number of cells in each part of the record
 * @param out Buffer with space for ranges->record_cells cells. Not the property itself
 * @param range The record. Its cells have to be set, the first cell of a PCI address is copied from there
 * @return Where the next record goes in the buffer
 */
uint32_t* dt_write_bus_range(const struct BusRanges* ranges, uint32_t* out, const struct BusRange* range);

#ifdef __cplusplus
}
#endif

#endif /* _DEVICETREE_H */
