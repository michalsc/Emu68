/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    Copyright © Emu68 contributors, see AUTHORS
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include <stdint.h>
#include "support.h"
#include "devicetree.h"
#include "tlsf.h"
#include "DuffCopy.h"

#define NULL ((void*)0)

#define D(x)

of_node_t *root = NULL;
static uint32_t *data;
static char *strings;

of_node_t * dt_make_node(const char *name)
{
    of_node_t *e = NULL;
    
    if (name != NULL)
    {
        e = tlsf_malloc(tlsf, sizeof(of_node_t));
        
        if (e != NULL)
        {
            e->on_children = NULL;
            e->on_properties = NULL;
            e->on_name = tlsf_malloc(tlsf, strlen(name) + 1);
            memcpy(e->on_name, name, strlen(name) + 1);
        }
    }

    return e;
}

void dt_add_property(of_node_t *node, const char *propname, const void *propvalue, uint32_t proplen)
{
    if (node && propname) {
        if (propvalue == NULL)
            proplen = 0;

        of_property_t *prop = tlsf_malloc(tlsf, sizeof(of_property_t));
        prop->op_built_in = false;
        prop->op_length = proplen;
        prop->op_name = tlsf_malloc(tlsf, strlen(propname) + 1);
        prop->op_next = node->on_properties;

        memcpy(prop->op_name, propname, strlen(propname) + 1);
        if (propvalue != NULL && proplen > 0)
        {
            prop->op_value = tlsf_malloc(tlsf, proplen);
            memcpy(prop->op_value, propvalue, proplen);
        }
        else
        {
            prop->op_length = 0;
            prop->op_value = NULL;
        }

        node->on_properties = prop;
    }
}

void dt_rem_property(of_node_t *node, of_property_t *prop)
{
    if (node && prop)
    {
        of_property_t *p = node->on_properties;
        of_property_t *prev = NULL;

        while (p)
        {
            if (p == prop)
            {
                if (prev)
                    prev->op_next = p->op_next;
                else
                    node->on_properties = p->op_next;

                if (!p->op_built_in)
                {
                    if (p->op_name)
                        tlsf_free(tlsf, p->op_name);
                    if (p->op_value)
                        tlsf_free(tlsf, p->op_value);
                }
                tlsf_free(tlsf, p);
                break;
            }
            prev = p;
            p = p->op_next;
        }
    }
}

void dt_set_property(of_node_t* node, const char* propname, const void* propvalue, uint32_t proplen)
{
    if (node && propname) {
        of_property_t* old = dt_find_property(node, propname);

        /* Same length: overwrite it, so that the blob of the firmware gets the new value as well */
        if (old && propvalue && proplen == old->op_length) {
            memmove(old->op_value, propvalue, proplen);
            return;
        }

        /* Add first, the new value may be a part of the old one */
        dt_add_property(node, propname, propvalue, proplen);
        dt_rem_property(node, old);
    }
}

uint64_t dt_read_cells(const uint32_t* cells, uint32_t count)
{
    uint64_t value = 0;

    /* Only the last two cells stay in the value, the ones before are shifted out */
    for (uint32_t i = 0; i < count; i++) {
        value = (value << 32) | BE32(cells[i]);
    }

    return value;
}

void dt_write_cells(uint32_t* cells, uint32_t count, uint64_t value)
{
    if (count > 0) {
        cells[count - 1] = BE32((uint32_t)value);
    }
    if (count > 1) {
        cells[count - 2] = BE32((uint32_t)(value >> 32));
    }
}

bool dt_get_bus_ranges(of_node_t* bus, const char* propname, struct BusRanges* ranges)
{
    const of_property_t* property = dt_find_property(bus, propname);

    if (!property) {
        return false;
    }

    ranges->records = property->op_value;
    ranges->child_cells = dt_get_property_value_u32(bus, "#address-cells", DT_DEFAULT_ADDRESS_CELLS, FALSE);
    ranges->parent_cells =
        dt_get_property_value_u32(bus->on_parent, "#address-cells", DT_DEFAULT_ADDRESS_CELLS, FALSE);
    ranges->size_cells = dt_get_property_value_u32(bus, "#size-cells", DT_DEFAULT_SIZE_CELLS, FALSE);
    ranges->record_cells = ranges->child_cells + ranges->parent_cells + ranges->size_cells;
    ranges->count = ranges->record_cells ? property->op_length / (ranges->record_cells * sizeof(uint32_t)) : 0;

    return property->op_length != 0;
}

struct BusRange dt_read_bus_range(const struct BusRanges* ranges, uint32_t index)
{
    uint32_t* cells = ranges->records + index * ranges->record_cells;
    struct BusRange range;

    range.cells = cells;
    range.child = dt_read_cells(cells, ranges->child_cells);
    range.parent = dt_read_cells(cells + ranges->child_cells, ranges->parent_cells);
    range.size = dt_read_cells(cells + ranges->child_cells + ranges->parent_cells, ranges->size_cells);

    return range;
}

uint32_t* dt_write_bus_range(const struct BusRanges* ranges, uint32_t* out, const struct BusRange* range)
{
    /* Three cells of a PCI child address: the first one is not a part of the number, keep it */
    memcpy(out, range->cells, ranges->child_cells * sizeof(uint32_t));
    dt_write_cells(out, ranges->child_cells, range->child);
    out += ranges->child_cells;
    dt_write_cells(out, ranges->parent_cells, range->parent);
    out += ranges->parent_cells;
    dt_write_cells(out, ranges->size_cells, range->size);

    return out + ranges->size_cells;
}

void dt_add_node(of_node_t *parent, of_node_t *node)
{
    if (parent == NULL) {
        parent = root;
    }

    if (node) {
        node->on_parent = parent;
        node->on_next = parent->on_children;
        parent->on_children = node;
    }
}

void dt_rem_node(of_node_t* node)
{
    if (node && node->on_parent) {
        of_node_t* child = node->on_parent->on_children;
        of_node_t* prev = NULL;

        while (child) {
            if (child == node) {
                if (prev) {
                    prev->on_next = node->on_next;
                } else {
                    node->on_parent->on_children = node->on_next;
                }
                break;
            }
            prev = child;
            child = child->on_next;
        }
    }
}

of_node_t * dt_build_node(of_node_t *parent)
{
    of_node_t *e = tlsf_malloc(tlsf, sizeof(of_node_t));

    if (e != NULL)
    {
        e->on_next = NULL;
        if (parent != NULL)
        {
            e->on_next = parent->on_children;
            parent->on_children = e;
        }
        e->on_parent = parent;
        e->on_children = NULL;
        e->on_properties = NULL;
        e->on_name = (char *)data;
        data += (strlen((char *)data) + 4) / 4;
        uint32_t tmp;

        D(kprintf("[BOOT] new node %s\n", e->on_name));

        while(1)
        {
            D(kprintf("[BOOT] data=%08x @ %08x\n", data, *data));
            switch (tmp = BE32(*data++))
            {
                case FDT_BEGIN_NODE:
                {
                    dt_build_node(e);
                    break;
                }

                case FDT_PROP:
                {
                    of_property_t *p = tlsf_malloc(tlsf, sizeof(of_property_t));
                    p->op_built_in = true;
                    p->op_length = BE32(*data++);
                    p->op_name = &strings[BE32(*data++)];
                    if (p->op_length)
                        p->op_value = data;
                    else
                        p->op_value = NULL;
                    p->op_next = e->on_properties;
                    e->on_properties = p;
                    data += (p->op_length + 3)/4;
                    D(kprintf("[BOOT] prop %s with length %d\n", p->op_name, p->op_length));
                    break;
                }

                case FDT_NOP:
                    break;

                case FDT_END_NODE:
                    return e;

                default:
                    D(kprintf("[BOOT] unknown node %08x\n", tmp));
            }
        }
    }
    return e;
}

static struct fdt_header *hdr;

long dt_total_size()
{
    if (hdr != NULL)
        return BE32(hdr->totalsize);
    else
        return 0;
}

void * dt_fdt_base()
{
    return hdr;
}

of_node_t * dt_parse(void *dt)
{
    uint32_t token = 0;

    hdr = dt;

    D(kprintf("[BOOT] Checking device tree at %08x\n", hdr));
    D(kprintf("[BOOT] magic=%08x\n", BE32(hdr->magic)));

    if (hdr->magic == BE32(FDT_MAGIC))
    {
        D(kprintf("[BOOT] Appears to be a valid device tree\n"));
        D(kprintf("[BOOT] size=%d\n", BE32(hdr->totalsize)));
        D(kprintf("[BOOT] off_dt_struct=%d\n", BE32(hdr->off_dt_struct)));
        D(kprintf("[BOOT] off_dt_strings=%d\n", BE32(hdr->off_dt_strings)));
        D(kprintf("[BOOT] off_mem_rsvmap=%d\n", BE32(hdr->off_mem_rsvmap)));

        /* Device tree is assumed to be valid. Move it into our own memory */
        dt = tlsf_malloc_aligned(tlsf, (BE32(hdr->totalsize) + 3) & ~3, 4096);
        DuffCopy(dt, (void *)hdr, (BE32(hdr->totalsize) + 3) >> 2);
        hdr = dt;

        D(kprintf("[BOOT] Moved device tree to %p\n", dt));

        strings = (char*)dt + BE32(hdr->off_dt_strings);
        data = (uint32_t*)((char*)dt + BE32(hdr->off_dt_struct));

        if (hdr->off_mem_rsvmap)
        {
            struct fdt_reserve_entry *rsrvd = (void*)((intptr_t)dt + BE32(hdr->off_mem_rsvmap));

            while (rsrvd->address != 0 || rsrvd->size != 0) {
                D(kprintf("[BOOT]   reserved: %08x-%08x\n",
                    (uint32_t)BE64(rsrvd->address),
                    (uint32_t)(BE64(rsrvd->address) + BE64(rsrvd->size - 1)))
                );
                rsrvd++;
            }
        }

        do
        {
            token = BE32(*data++);

            switch (token)
            {
                case FDT_BEGIN_NODE:
                    root = dt_build_node(NULL);
                    break;
                case FDT_PROP:
                {
                    kprintf("[BOOT] Property outside root node?");
                    break;
                }
                default:
                    D(kprintf("[BOOT] unknown node %08x\n", token));
            }
        } while (token != FDT_END);
    }
    else
    {
        hdr = NULL;
    }

    return root;
}

static of_node_t * dt_find_by_phandle(uint32_t phandle, of_node_t *root)
{
    of_property_t *p = dt_find_property(root, "phandle");

    if (p && *((uint32_t *)p->op_value) == BE32(phandle))
        return root;
    else {
        of_node_t *c;
        for (c=root->on_children; c; c = c->on_next)
        {
            of_node_t *found = dt_find_by_phandle(phandle, c);
            if (found)
                return found;
        }
    }
    return NULL;
}

of_node_t * dt_find_node_by_phandle(uint32_t phandle)
{
    return dt_find_by_phandle(phandle, root);
}

#define MAX_KEY_SIZE    64
char ptrbuf[64];

int _dt_strcmp(const char *s1, const char *s2)
{
    while (*s1 == *s2++)
        if (*s1++ == '\0')
            return (0);

    if (*s1 == 0 && s2[-1] == '@') {
        return 0;
    }
    return (*(const unsigned char *)s1 - *(const unsigned char *)(s2 - 1));
}

of_node_t * dt_find_node(const char *key)
{
    int i;
    of_node_t *node, *ret = NULL;

    if (key == NULL)
        return root;

    if (key[0] == '/' && key[1] == 0)
        return root;

    if (*key == '/')
    {
        ret = root;

        while(*key)
        {
            int found = 0;

            key++;
            for (i=0; i < 63; i++)
            {
                if (*key == '/' || *key == 0)
                    break;
                ptrbuf[i] = *key++;
            }

            ptrbuf[i] = 0;

            for (node = ret->on_children; node; node = node->on_next)
            {
                if (!_dt_strcmp(ptrbuf, node->on_name))
                {
                    ret = node;
                    found = 1;
                    break;
                }
            }

            if (!found)
                return NULL;
        }
    }

    return ret;
}

of_property_t *dt_find_property(void *key, const char *propname)
{
    of_node_t *node = (of_node_t *)key;
    of_property_t *p, *prop = NULL;

    if (node)
    {
        for (p=node->on_properties; p; p=p->op_next)
        {
            if (!strcmp(p->op_name, propname))
            {
                prop = p;
                break;
            }
        }
    }
    return prop;
}

uint32_t dt_get_property_value_u32(void *key, const char *propname, uint32_t def_val, int check_parent)
{
    uint32_t ret = def_val;
    of_node_t *node = (of_node_t *)key;
    of_property_t *p = NULL;

    while (node != NULL)
    {
        p = dt_find_property(node, propname);

        if (p != NULL)
        {
            if (p->op_length >= 4)
            {
                ret = BE32(*(uint32_t *)p->op_value);
            }

            return ret;
        } else if (check_parent == 0) {
            return ret;
        }

        node = node->on_parent;
    }
    return ret;
}

char fill[] = "                         ";

void dt_dump_node(of_node_t *n, int level)
{
    of_property_t *p;
    of_node_t *c;

    kprintf("[BOOT] %s%s\n", &fill[25-2*level], n->on_name);
    for (p = n->on_properties; p; p = p->op_next)
    {
        kprintf("[BOOT] %s  %s=", &fill[25-2*level], p->op_name);
        for (unsigned i=0; i < p->op_length; i++) {
            char *pchar = (char*)(p->op_value) + i;
            if (*pchar >= ' ' && *pchar <= 'z')
                kprintf("%c", *pchar);
            else
                kprintf(".");
        }

        if (p->op_length) {
            kprintf(" (");
            unsigned max = 16;
            if (max > p->op_length)
                max = p->op_length;

            for (unsigned i=0; i < p->op_length; i++) {
                char *pchar = (char*)(p->op_value) + i;
                kprintf("%02x", *pchar);
            }
            kprintf(")");
        }
        kprintf("\n");
    }

    for (c = n->on_children; c; c = c->on_next)
    {
        dt_dump_node(c, level+1);
    }
}

bool dt_is_compatible(of_node_t *node, const char *name)
{
    of_property_t *p = dt_find_property(node, "compatible");

    if (p == NULL || p->op_value == NULL)
        return false;

    const char *s = p->op_value;
    const char *end = s + p->op_length;

    while (s < end)
    {
        if (!strcmp(s, name))
            return true;
        s += strlen(s) + 1;
    }

    return false;
}

void dt_dump_tree()
{
    kprintf("[BOOT] Device Tree dump:\n");

    dt_dump_node(root, 0);
}

/*
    Flatten the tree as it is now. The blob the firmware gave (dt_fdt_base()) knows nothing of the nodes and properties
    added since it was parsed, nor of the values that were replaced rather than changed in place.
    Returns a block of tlsf memory, its length in *size. If watch is a property of the tree, *watch_offset is the
    offset of its value in the block.
*/
struct flat {
    uint32_t *data;
    uint32_t data_len;
    uint32_t data_room;
    char *strings;
    uint32_t strings_len;
    of_property_t *watch;
    uint32_t watch_word;
};

static void flat_words(struct flat *f, const uint32_t *words, uint32_t count)
{
    if (f->data_len + count > f->data_room) {
        f->data_room = f->data_len + count + 1024;
        f->data = tlsf_realloc(tlsf, f->data, sizeof(uint32_t) * f->data_room);
    }

    while (count--)
        f->data[f->data_len++] = *words++;
}

static void flat_word(struct flat *f, uint32_t word)
{
    flat_words(f, &word, 1);
}

static uint32_t flat_string(struct flat *f, const char *str)
{
    uint32_t idx = 0;
    uint32_t len = strlen(str) + 1;

    while (idx < f->strings_len) {
        if (strcmp(str, &f->strings[idx]) == 0)
            return idx;
        idx += strlen(&f->strings[idx]) + 1;
    }

    f->strings = tlsf_realloc(tlsf, f->strings, f->strings_len + len);
    memcpy(&f->strings[f->strings_len], str, len);
    f->strings_len += len;

    return idx;
}

static void flat_node(struct flat *f, of_node_t *node)
{
    flat_word(f, BE32(FDT_BEGIN_NODE));
    flat_words(f, (const uint32_t *)node->on_name, (strlen(node->on_name) + 4) >> 2);

    for (of_property_t *prop = node->on_properties; prop; prop = prop->op_next) {
        flat_word(f, BE32(FDT_PROP));
        flat_word(f, BE32(prop->op_length));
        flat_word(f, BE32(flat_string(f, prop->op_name)));
        if (prop == f->watch)
            f->watch_word = f->data_len;
        flat_words(f, (const uint32_t *)prop->op_value, (prop->op_length + 3) >> 2);
    }

    for (of_node_t *child = node->on_children; child; child = child->on_next)
        flat_node(f, child);

    flat_word(f, BE32(FDT_END_NODE));
}

void *dt_flatten(uint32_t *size, of_property_t *watch, uint32_t *watch_offset)
{
    struct flat f = { NULL, 0, 0, NULL, 0, watch, 0 };
    struct fdt_header *fdt;
    uint32_t struct_size, total;
    const uint32_t off_struct = sizeof(struct fdt_header) + sizeof(struct fdt_reserve_entry);

    if (root == NULL)
        return NULL;

    flat_node(&f, root);
    flat_word(&f, BE32(FDT_END));

    struct_size = f.data_len * sizeof(uint32_t);
    total = off_struct + struct_size + f.strings_len;

    fdt = tlsf_malloc(tlsf, (total + 3) & ~3);
    if (fdt != NULL) {
        memset(fdt, 0, off_struct);
        fdt->magic = BE32(FDT_MAGIC);
        fdt->totalsize = BE32(total);
        fdt->off_dt_struct = BE32(off_struct);
        fdt->off_dt_strings = BE32(off_struct + struct_size);
        fdt->off_mem_rsvmap = BE32(sizeof(struct fdt_header));
        fdt->version = BE32(17);
        fdt->last_comp_version = BE32(16);
        fdt->size_dt_strings = BE32(f.strings_len);
        fdt->size_dt_struct = BE32(struct_size);
        memcpy((uint8_t *)fdt + off_struct, f.data, struct_size);
        memcpy((uint8_t *)fdt + off_struct + struct_size, f.strings, f.strings_len);

        if (size)
            *size = total;
        if (watch_offset)
            *watch_offset = off_struct + f.watch_word * sizeof(uint32_t);
    }

    tlsf_free(tlsf, f.data);
    tlsf_free(tlsf, f.strings);

    return fdt;
}
