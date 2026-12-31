/* runtime/runtime.c - functions linked into every compiled AXM Static program */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void axms_fail(int line, const char* message);

void axms_begin(void) { fputs("[AXIOM] ", stdout); }
void axms_end(void) {
    putchar('\n');
    fflush(stdout);
}

void axms_int(long long value) { printf("%lld", value); }
void axms_uint(unsigned long long value) { printf("%llu", value); }
void axms_bool(int value) { fputs(value ? "TRUE" : "FALSE", stdout); }
void axms_char(int value) { putchar(value); }
void axms_str(const char* value) { fputs(value, stdout); }

/* shortest text that reads back as the same number, always with a decimal point
   (very large and very small numbers use an exponent) */
static int same(const char* text, double value, int single) {
    return single ? strtof(text, NULL) == (float)value
                  : strtod(text, NULL) == value;
}

static void format_real(char* text, size_t size_of_text, double value, int single) {
    if (isnan(value) || isinf(value)) {
        snprintf(text, size_of_text, "%g", value);
        return;
    }
    const double size = fabs(value);
    if (value == 0.0 || (size >= 1e-4 && size < 1e16)) {
        for (int digits = 1; digits <= 21; ++digits) {
            snprintf(text, size_of_text, "%.*f", digits, value);
            if (same(text, value, single)) break;
        }
    } else {
        for (int digits = 1; digits <= 17; ++digits) {
            snprintf(text, size_of_text, "%.*g", digits, value);
            if (same(text, value, single)) break;
        }
    }
}

static void print_real(double value, int single) {
    char text[64];
    format_real(text, sizeof text, value, single);
    fputs(text, stdout);
}

void axms_float(double value) { print_real(value, 0); }
void axms_float32(double value) { print_real(value, 1); }

void axms_sleep(double seconds) {
    if (!(seconds > 0)) return; /* zero, negative, or NaN */
    if (seconds > 1e9) seconds = 1e9;
    struct timespec left;
    left.tv_sec = (time_t)seconds;
    left.tv_nsec = (long)((seconds - (double)left.tv_sec) * 1e9);
    while (nanosleep(&left, &left) != 0) {
        /* interrupted: sleep the remaining time */
    }
}

void axms_fail(int line, const char* message) {
    fflush(stdout);
    fprintf(stderr, "[AXIOM] Error: %s (line %d)\n", message, line);
    exit(1);
}

/* ---------- heap values: STR, LIST, DICT ---------- */
/* every variable owns its own copy; the compiled program frees it */
static void* checked(void* memory) {
    if (!memory) {
        fflush(stdout);
        fputs("[AXIOM] Error: out of memory\n", stderr);
        exit(1);
    }
    return memory;
}

/* NULL stays NULL */
char* axms_str_copy(const char* text) {
    if (!text) return NULL;
    const size_t size = strlen(text) + 1;
    return memcpy(checked(malloc(size)), text, size);
}

void axms_str_free(char* text) { free(text); }

long long axms_str_length(const char* text) { return (long long)strlen(text); }

char* axms_str_concat(const char* a, const char* b) {
    const size_t left = strlen(a), right = strlen(b);
    char* result = checked(malloc(left + right + 1));
    memcpy(result, a, left);
    memcpy(result + left, b, right + 1);
    return result;
}

char axms_str_at(const char* text, long long index, int line) {
    if (index < 0 || index >= axms_str_length(text)) axms_fail(line, "STR index out of range");
    if ((unsigned char)text[index] > 127) axms_fail(line, "STR index hits a non-ASCII character");
    return text[index];
}

char* axms_str_from_int(long long value) {
    char text[32];
    snprintf(text, sizeof text, "%lld", value);
    return axms_str_copy(text);
}

char* axms_str_from_uint(unsigned long long value) {
    char text[32];
    snprintf(text, sizeof text, "%llu", value);
    return axms_str_copy(text);
}

char* axms_str_from_float(double value) {
    char text[64];
    format_real(text, sizeof text, value, 0);
    return axms_str_copy(text);
}

char* axms_str_from_float32(double value) {
    char text[64];
    format_real(text, sizeof text, value, 1);
    return axms_str_copy(text);
}

char* axms_str_from_bool(int value) { return axms_str_copy(value ? "TRUE" : "FALSE"); }

char* axms_str_from_char(int value) {
    const char text[2] = {(char)value, '\0'};
    return axms_str_copy(text);
}

/* ---------- LIST ---------- */
typedef struct {
    long long length;
    long long capacity;
    long long size; /* bytes per item */
    int owns;       /* what the items are: 0 plain, 1 STR, 2 LIST */
    char* items;
} AxList;

AxList* axms_list_new(long long size, long long length, int owns) {
    AxList* list = checked(malloc(sizeof *list));
    list->length = length;
    list->capacity = length > 4 ? length : 4;
    list->size = size;
    list->owns = owns;
    list->items = checked(calloc((size_t)list->capacity, (size_t)size));
    return list;
}

static void** list_item(const AxList* list, long long index) {
    return (void**)(list->items + index * list->size);
}

AxList* axms_list_copy(const AxList* from) {
    if (!from) return NULL;
    AxList* list = axms_list_new(from->size, from->length, from->owns);
    memcpy(list->items, from->items, (size_t)(from->length * from->size));
    for (long long i = 0; list->owns && i < list->length; ++i)
        *list_item(list, i) = list->owns == 1
            ? (void*)axms_str_copy(*list_item(from, i))
            : (void*)axms_list_copy(*list_item(from, i));
    return list;
}

void axms_list_free(AxList* list) {
    if (!list) return;
    for (long long i = 0; list->owns && i < list->length; ++i) {
        if (list->owns == 1)
            free(*list_item(list, i));
        else
            axms_list_free(*list_item(list, i));
    }
    free(list->items);
    free(list);
}

long long axms_list_length(const AxList* list) { return list->length; }

void* axms_list_at(AxList* list, long long index, int line) {
    if (index < 0 || index >= list->length) axms_fail(line, "List index out of range");
    return list->items + index * list->size;
}

/* grows the list by one and returns where the new item goes */
void* axms_list_push(AxList* list) {
    if (list->length == list->capacity) {
        list->capacity *= 2;
        list->items = checked(realloc(list->items, (size_t)(list->capacity * list->size)));
    }
    return list->items + list->length++ * list->size;
}

/* the returned item must be read before the next push */
void* axms_list_pop(AxList* list, int line) {
    if (list->length == 0) axms_fail(line, "POP from an empty list");
    return list->items + --list->length * list->size;
}

/* ---------- DICT ---------- */
/* entries stay in insertion order; 'table' is a hash index into them */
typedef struct {
    long long key;   /* the number, or a STR pointer */
    long long value; /* any value fits in 8 bytes */
} AxEntry;

typedef struct {
    long long length;
    long long capacity;
    AxEntry* entries;
    long long* table; /* entry number + 1, 0 means free */
    size_t slots;     /* size of 'table', a power of two, at least 2 * capacity */
    int string_keys;
    int string_values;
} AxDict;

static char* as_text(long long bits) { return (char*)(intptr_t)bits; }
static long long as_bits(const char* text) { return (long long)(intptr_t)text; }

static size_t hash_key(const AxDict* dict, long long key) {
    unsigned long long hash = 1469598103934665603ULL;
    if (dict->string_keys) {
        for (const unsigned char* c = (const unsigned char*)as_text(key); *c; ++c)
            hash = (hash ^ *c) * 1099511628211ULL;
    } else {
        hash = (unsigned long long)key * 11400714819323198485ULL;
        hash ^= hash >> 32;
    }
    return (size_t)hash;
}

/* the table slot that holds 'key', or the free one where it belongs */
static size_t probe(const AxDict* dict, long long key) {
    size_t slot = hash_key(dict, key) & (dict->slots - 1);
    while (dict->table[slot]) {
        const long long other = dict->entries[dict->table[slot] - 1].key;
        if (dict->string_keys ? strcmp(as_text(other), as_text(key)) == 0 : other == key)
            break;
        slot = (slot + 1) & (dict->slots - 1);
    }
    return slot;
}

static void reindex(AxDict* dict) {
    memset(dict->table, 0, dict->slots * sizeof *dict->table);
    for (long long i = 0; i < dict->length; ++i)
        dict->table[probe(dict, dict->entries[i].key)] = i + 1;
}

static void grow(AxDict* dict, long long capacity) {
    dict->capacity = capacity;
    dict->entries = checked(realloc(dict->entries, (size_t)capacity * sizeof *dict->entries));
    dict->slots = 8;
    while (dict->slots < (size_t)capacity * 2) dict->slots *= 2;
    dict->table = checked(realloc(dict->table, dict->slots * sizeof *dict->table));
    reindex(dict);
}

AxDict* axms_dict_new(int string_keys, int string_values) {
    AxDict* dict = checked(calloc(1, sizeof *dict));
    dict->string_keys = string_keys;
    dict->string_values = string_values;
    grow(dict, 4);
    return dict;
}

long long axms_dict_length(const AxDict* dict) { return dict->length; }

/* where the value of 'key' is stored; a new key starts with a zero value */
void* axms_dict_slot(AxDict* dict, long long key) {
    size_t slot = probe(dict, key);
    if (dict->table[slot]) return &dict->entries[dict->table[slot] - 1].value;
    if (dict->length == dict->capacity) {
        grow(dict, dict->capacity * 2);
        slot = probe(dict, key);
    }
    AxEntry* entry = &dict->entries[dict->length];
    entry->key = dict->string_keys ? as_bits(axms_str_copy(as_text(key))) : key;
    entry->value = 0;
    dict->table[slot] = ++dict->length;
    return &entry->value;
}

int axms_dict_has(const AxDict* dict, long long key) {
    return dict->table[probe(dict, key)] != 0;
}

void* axms_dict_at(AxDict* dict, long long key, int line) {
    const long long found = dict->table[probe(dict, key)];
    if (!found) axms_fail(line, "DICT has no such key");
    return &dict->entries[found - 1].value;
}

void axms_dict_remove(AxDict* dict, long long key, int line) {
    const long long found = dict->table[probe(dict, key)];
    if (!found) axms_fail(line, "DICT has no such key");
    AxEntry* entry = &dict->entries[found - 1];
    if (dict->string_keys) free(as_text(entry->key));
    if (dict->string_values) free(as_text(entry->value));
    memmove(entry, entry + 1, (size_t)(dict->length - found) * sizeof *entry);
    --dict->length;
    reindex(dict);
}

AxDict* axms_dict_copy(const AxDict* from) {
    if (!from) return NULL;
    AxDict* dict = axms_dict_new(from->string_keys, from->string_values);
    for (long long i = 0; i < from->length; ++i) {
        long long value = from->entries[i].value;
        if (from->string_values) value = as_bits(axms_str_copy(as_text(value)));
        *(long long*)axms_dict_slot(dict, from->entries[i].key) = value;
    }
    return dict;
}

void axms_dict_free(AxDict* dict) {
    if (!dict) return;
    for (long long i = 0; i < dict->length; ++i) {
        if (dict->string_keys) free(as_text(dict->entries[i].key));
        if (dict->string_values) free(as_text(dict->entries[i].value));
    }
    free(dict->entries);
    free(dict->table);
    free(dict);
}

/* a new LIST of the keys, in insertion order; 'size' is the size of one key */
AxList* axms_dict_keys(const AxDict* dict, long long size) {
    AxList* list = axms_list_new(size, dict->length, dict->string_keys);
    for (long long i = 0; i < dict->length; ++i) {
        long long key = dict->entries[i].key;
        if (dict->string_keys) key = as_bits(axms_str_copy(as_text(key)));
        /* little endian: the low bytes come first */
        memcpy(list->items + i * size, &key, (size_t)size);
    }
    return list;
}