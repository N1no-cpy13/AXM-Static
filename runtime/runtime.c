/* runtime/runtime.c - functions linked into every compiled AXM Static program */
#include <errno.h>
#include <math.h>
#include <regex.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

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

/* ---------- errors ---------- */
/* axms_fail only records the error; the compiled code checks the flag,
   frees what it holds, and jumps to OTHERWISE or returns to its caller */
int axms_error_flag = 0;
static char* error_message = NULL;
static long long error_line = 0;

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

void axms_fail(int line, const char* message) {
    free(error_message);
    error_message = axms_str_copy(message);
    error_line = line;
    axms_error_flag = 1;
}

long long axms_error_line(void) { return error_line; }

/* hands the message to OTHERWISE and clears the error */
char* axms_error_take(void) {
    char* message = error_message;
    error_message = NULL;
    axms_error_flag = 0;
    return message;
}

void axms_uncaught(void) {
    fflush(stdout);
    fprintf(stderr, "[AXIOM] Error: %s (line %lld)\n", error_message, error_line);
    free(error_message);
    exit(1);
}

/* ---------- recursion ---------- */
/* stops a CUE before the stack runs out, which would only show a segfault */
#define AXMS_MAX_DEPTH 200000
static uintptr_t stack_start;
static size_t stack_room;
static long depth;

void axms_start(void) {
    char here;
    struct rlimit limit;
    size_t size = (size_t)8 << 20;
    if (getrlimit(RLIMIT_STACK, &limit) == 0)
        size = limit.rlim_cur == RLIM_INFINITY ? (size_t)512 << 20 : (size_t)limit.rlim_cur;
    stack_start = (uintptr_t)&here;
    stack_room = size - size / 8; /* keep a margin for the error itself */
}

int axms_enter(void) {
    char here;
    ++depth;
    const uintptr_t now = (uintptr_t)&here; /* the stack grows downward */
    return depth > AXMS_MAX_DEPTH || (now < stack_start && stack_start - now > stack_room);
}

void axms_leave(void) { --depth; }

/* ---------- ENUM ---------- */
/* 'type' is E followed by the names, separated by commas */
static const char* enum_name(const char* type, int value, size_t* length) {
    const char* at = type + 1;
    for (;;) { /* number:name pairs */
        char* colon;
        const long number = strtol(at, &colon, 10);
        *length = strcspn(colon + 1, ",");
        if (number == value || !colon[1 + *length]) return colon + 1;
        at = colon + *length + 2;
    }
}

void axms_enum(int value, const char* type) {
    size_t length;
    const char* name = enum_name(type, value, &length);
    fwrite(name, 1, length, stdout);
}

static char* copy_part(const char* text, size_t length) {
    char* result = checked(malloc(length + 1));
    memcpy(result, text, length);
    result[length] = '\0';
    return result;
}

char* axms_enum_text(int value, const char* type) {
    size_t length;
    const char* name = enum_name(type, value, &length);
    return copy_part(name, length);
}

/* ---------- STR ---------- */
void axms_str_free(char* text) { free(text); }

long long axms_str_length(const char* text) { return (long long)strlen(text); }

int axms_str_compare(const char* a, const char* b) {
    const int result = strcmp(a, b);
    return (result > 0) - (result < 0);
}

char* axms_str_concat(const char* a, const char* b) {
    const size_t left = strlen(a), right = strlen(b);
    char* result = checked(malloc(left + right + 1));
    memcpy(result, a, left);
    memcpy(result + left, b, right + 1);
    return result;
}

char axms_str_at(const char* text, long long index, int line) {
    if (index < 0 || index >= axms_str_length(text)) {
        axms_fail(line, "STR index out of range");
        return 0;
    }
    if ((unsigned char)text[index] > 127) {
        axms_fail(line, "STR index hits a non-ASCII character");
        return 0;
    }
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

/* ---------- STR to number ---------- */
/* optional sign, then digits only */
static int digits_only(const char* text, int line, int signs) {
    const char* digits = text + (signs && (*text == '-' || *text == '+'));
    if (*digits && !digits[strspn(digits, "0123456789")]) return 1;
    axms_fail(line, "STR is not a valid number");
    return 0;
}

long long axms_str_to_int(const char* text, int line) {
    if (!digits_only(text, line, 1)) return 0;
    errno = 0;
    const long long value = strtoll(text, NULL, 10);
    if (errno == ERANGE) axms_fail(line, "number in STR is too large");
    return value;
}

unsigned long long axms_str_to_uint(const char* text, int line) {
    if (!digits_only(text, line, 0)) return 0;
    errno = 0;
    const unsigned long long value = strtoull(text, NULL, 10);
    if (errno == ERANGE) axms_fail(line, "number in STR is too large");
    return value;
}

double axms_str_to_float(const char* text, int line) {
    char* end = NULL;
    double value = 0;
    if (*text && !text[strspn(text, "0123456789+-.eE")]) value = strtod(text, &end);
    if (!end || *end) {
        axms_fail(line, "STR is not a valid number");
        return 0;
    }
    if (isinf(value)) axms_fail(line, "number in STR is too large");
    return value;
}

/* ---------- LIST and DICT ----------
   'type' describes a stored value:
     1 2 4 8 signed, B H I Q unsigned, f d floating, b BOOL, c CHAR, s STR,
     L + item, D + key + value, ? + type (nullable: a flag, then the value)  */
typedef struct {
    long long length;
    long long capacity;
    long long size;   /* bytes per item */
    const char* type; /* of an item */
    char* items;
} AxList;

/* entries stay in insertion order; 'table' is a hash index into them */
typedef struct {
    long long key;      /* the number, or a STR pointer */
    long long value[2]; /* any value fits in 16 bytes */
} AxEntry;

typedef struct {
    long long length;
    long long capacity;
    AxEntry* entries;
    long long* table; /* entry number + 1, 0 means free */
    size_t slots;     /* size of 'table', a power of two, at least 2 * capacity */
    const char* key_type;
    const char* value_type;
} AxDict;

AxList* axms_list_copy(const AxList* from);
void axms_list_free(AxList* list);
AxDict* axms_dict_copy(const AxDict* from);
void axms_dict_free(AxDict* dict);

static size_t size_of(const char* type) {
    switch (*type) {
        case '?': return 2 * size_of(type + 1);
        case '1': case 'B': case 'b': case 'c': return 1;
        case '2': case 'H': return 2;
        case '4': case 'I': case 'f': case 'E': return 4;
        default: return 8;
    }
}

/* turns a bit for bit copy of a value into a real copy */
static void own_value(void* data, const char* type) {
    void** pointer = data;
    switch (*type) {
        case 's': *pointer = axms_str_copy(*pointer); break;
        case 'L': *pointer = axms_list_copy(*pointer); break;
        case 'D': *pointer = axms_dict_copy(*pointer); break;
        case '?': own_value((char*)data + size_of(type + 1), type + 1); break;
        default: break;
    }
}

static void drop_value(void* data, const char* type) {
    void** pointer = data;
    switch (*type) {
        case 's': free(*pointer); break;
        case 'L': axms_list_free(*pointer); break;
        case 'D': axms_dict_free(*pointer); break;
        case '?': drop_value((char*)data + size_of(type + 1), type + 1); break;
        default: break;
    }
}

/* items start as zero bytes */
AxList* axms_list_new(const char* type, long long length) {
    AxList* list = checked(malloc(sizeof *list));
    list->length = length;
    list->capacity = length > 4 ? length : 4;
    list->size = (long long)size_of(type);
    list->type = type;
    list->items = checked(calloc((size_t)list->capacity, (size_t)list->size));
    return list;
}

/* NULL stays NULL */
AxList* axms_list_copy(const AxList* from) {
    if (!from) return NULL;
    AxList* list = axms_list_new(from->type, from->length);
    memcpy(list->items, from->items, (size_t)(from->length * from->size));
    for (long long i = 0; i < list->length; ++i)
        own_value(list->items + i * list->size, list->type);
    return list;
}

void axms_list_free(AxList* list) {
    if (!list) return;
    for (long long i = 0; i < list->length; ++i)
        drop_value(list->items + i * list->size, list->type);
    free(list->items);
    free(list);
}

long long axms_list_length(const AxList* list) { return list->length; }

void* axms_list_at(AxList* list, long long index, int line) {
    if (index < 0 || index >= list->length) {
        axms_fail(line, "List index out of range");
        return NULL;
    }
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
    if (list->length == 0) {
        axms_fail(line, "POP from an empty list");
        return NULL;
    }
    return list->items + --list->length * list->size;
}

/* a new LIST of the characters, for FOR over a STR */
AxList* axms_str_chars(const char* text, int line) {
    const long long length = axms_str_length(text);
    for (long long i = 0; i < length; ++i)
        if ((unsigned char)text[i] > 127) {
            axms_fail(line, "FOR hit a non-ASCII character");
            return NULL;
        }
    AxList* list = axms_list_new("c", length);
    memcpy(list->items, text, (size_t)length);
    return list;
}

static char* as_text(long long bits) { return (char*)(intptr_t)bits; }

static size_t hash_key(const AxDict* dict, long long key) {
    unsigned long long hash = 1469598103934665603ULL;
    if (*dict->key_type == 's') {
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
        if (*dict->key_type == 's' ? strcmp(as_text(other), as_text(key)) == 0
                                   : other == key)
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

AxDict* axms_dict_new(const char* key_type, const char* value_type) {
    AxDict* dict = checked(calloc(1, sizeof *dict));
    dict->key_type = key_type;
    dict->value_type = value_type;
    grow(dict, 4);
    return dict;
}

long long axms_dict_length(const AxDict* dict) { return dict->length; }

/* where the value of 'key' is stored; a new key starts with a zero value */
void* axms_dict_slot(AxDict* dict, long long key) {
    size_t slot = probe(dict, key);
    if (dict->table[slot]) return dict->entries[dict->table[slot] - 1].value;
    if (dict->length == dict->capacity) {
        grow(dict, dict->capacity * 2);
        slot = probe(dict, key);
    }
    AxEntry* entry = &dict->entries[dict->length];
    memset(entry, 0, sizeof *entry);
    entry->key = key;
    own_value(&entry->key, dict->key_type);
    dict->table[slot] = ++dict->length;
    return entry->value;
}

int axms_dict_has(const AxDict* dict, long long key) {
    return dict->table[probe(dict, key)] != 0;
}

void* axms_dict_at(AxDict* dict, long long key, int line) {
    const long long found = dict->table[probe(dict, key)];
    if (!found) {
        axms_fail(line, "DICT has no such key");
        return NULL;
    }
    return dict->entries[found - 1].value;
}

void axms_dict_remove(AxDict* dict, long long key, int line) {
    const long long found = dict->table[probe(dict, key)];
    if (!found) {
        axms_fail(line, "DICT has no such key");
        return;
    }
    AxEntry* entry = &dict->entries[found - 1];
    drop_value(&entry->key, dict->key_type);
    drop_value(entry->value, dict->value_type);
    memmove(entry, entry + 1, (size_t)(dict->length - found) * sizeof *entry);
    --dict->length;
    reindex(dict);
}

AxDict* axms_dict_copy(const AxDict* from) {
    if (!from) return NULL;
    AxDict* dict = axms_dict_new(from->key_type, from->value_type);
    for (long long i = 0; i < from->length; ++i) {
        void* value = axms_dict_slot(dict, from->entries[i].key);
        memcpy(value, from->entries[i].value, sizeof from->entries[i].value);
        own_value(value, dict->value_type);
    }
    return dict;
}

void axms_dict_free(AxDict* dict) {
    if (!dict) return;
    for (long long i = 0; i < dict->length; ++i) {
        drop_value(&dict->entries[i].key, dict->key_type);
        drop_value(dict->entries[i].value, dict->value_type);
    }
    free(dict->entries);
    free(dict->table);
    free(dict);
}

/* a new LIST of the keys, in insertion order */
AxList* axms_dict_keys(const AxDict* dict) {
    AxList* list = axms_list_new(dict->key_type, dict->length);
    for (long long i = 0; i < dict->length; ++i) {
        void* item = list->items + i * list->size;
        /* little endian: the low bytes come first */
        memcpy(item, &dict->entries[i].key, (size_t)list->size);
        own_value(item, list->type);
    }
    return list;
}

/* ---------- comparing ---------- */
static int equal_values(const void* a, const void* b, const char* type);

int axms_equal(const void* a, const void* b, const char* type) {
    if (*type == 'L') {
        const AxList *left = a, *right = b;
        if (left->length != right->length) return 0;
        for (long long i = 0; i < left->length; ++i)
            if (!equal_values(left->items + i * left->size,
                              right->items + i * right->size, left->type))
                return 0;
        return 1;
    }
    /* DICT: the same keys with the same values, in any order */
    const AxDict *left = a, *right = b;
    if (left->length != right->length) return 0;
    for (long long i = 0; i < left->length; ++i) {
        const long long found = right->table[probe(right, left->entries[i].key)];
        if (!found || !equal_values(left->entries[i].value,
                                    right->entries[found - 1].value, left->value_type))
            return 0;
    }
    return 1;
}

static int equal_values(const void* a, const void* b, const char* type) {
    switch (*type) {
        case 'L': case 'D':
            return axms_equal(*(void* const*)a, *(void* const*)b, type);
        case 's': return strcmp(*(char* const*)a, *(char* const*)b) == 0;
        case 'f': return *(const float*)a == *(const float*)b;
        case 'd': return *(const double*)a == *(const double*)b;
        case '?': {
            const int left = *(const char*)a & 1, right = *(const char*)b & 1;
            if (left != right) return 0;
            const size_t offset = size_of(type + 1);
            return !left || equal_values((const char*)a + offset,
                                         (const char*)b + offset, type + 1);
        }
        default: return memcmp(a, b, size_of(type)) == 0;
    }
}

/* ---------- LIST and DICT as text ---------- */
typedef struct {
    char* text;
    size_t length, capacity;
} Text;

static void add(Text* out, const char* piece) {
    const size_t size = strlen(piece);
    if (out->length + size + 1 > out->capacity) {
        out->capacity = (out->length + size + 1) * 2;
        out->text = checked(realloc(out->text, out->capacity));
    }
    memcpy(out->text + out->length, piece, size + 1);
    out->length += size;
}

static void write_value(Text* out, const void* data, const char* type);

static void write_container(Text* out, const void* value, const char* type) {
    if (*type == 'L') {
        const AxList* list = value;
        add(out, "[");
        for (long long i = 0; i < list->length; ++i) {
            if (i) add(out, ", ");
            write_value(out, list->items + i * list->size, list->type);
        }
        add(out, "]");
    } else {
        const AxDict* dict = value;
        add(out, "{");
        for (long long i = 0; i < dict->length; ++i) {
            if (i) add(out, ", ");
            write_value(out, &dict->entries[i].key, dict->key_type);
            add(out, ": ");
            write_value(out, dict->entries[i].value, dict->value_type);
        }
        add(out, "}");
    }
}

static void write_value(Text* out, const void* data, const char* type) {
    char text[64] = "";
    switch (*type) {
        case 'L': case 'D': write_container(out, *(void* const*)data, type); return;
        case 's':
            add(out, "\"");
            add(out, *(char* const*)data);
            add(out, "\"");
            return;
        case '?':
            if (*(const char*)data & 1)
                write_value(out, (const char*)data + size_of(type + 1), type + 1);
            else
                add(out, "NULL");
            return;
        case '1': snprintf(text, sizeof text, "%d", *(const int8_t*)data); break;
        case '2': snprintf(text, sizeof text, "%d", *(const int16_t*)data); break;
        case '4': snprintf(text, sizeof text, "%d", *(const int32_t*)data); break;
        case '8': snprintf(text, sizeof text, "%lld", *(const long long*)data); break;
        case 'B': snprintf(text, sizeof text, "%u", *(const uint8_t*)data); break;
        case 'H': snprintf(text, sizeof text, "%u", *(const uint16_t*)data); break;
        case 'I': snprintf(text, sizeof text, "%u", *(const uint32_t*)data); break;
        case 'Q': snprintf(text, sizeof text, "%llu", *(const unsigned long long*)data); break;
        case 'f': format_real(text, sizeof text, *(const float*)data, 1); break;
        case 'd': format_real(text, sizeof text, *(const double*)data, 0); break;
        case 'b': add(out, *(const uint8_t*)data & 1 ? "TRUE" : "FALSE"); return;
        case 'c': snprintf(text, sizeof text, "'%c'", *(const char*)data); break;
        case 'E': {
            char* name = axms_enum_text(*(const int*)data, type);
            add(out, name);
            free(name);
            return;
        }
        default: break;
    }
    add(out, text);
}

char* axms_to_text(const void* value, const char* type) {
    Text out = {NULL, 0, 0};
    add(&out, "");
    write_container(&out, value, type);
    return out.text;
}

void axms_print(const void* value, const char* type) {
    char* text = axms_to_text(value, type);
    fputs(text, stdout);
    free(text);
}

/* ---------- STR methods ---------- */
/* positions and lengths count bytes, like LEN() */
int axms_str_has(const char* text, const char* part) { return strstr(text, part) != NULL; }

long long axms_str_find(const char* text, const char* part) {
    const char* found = strstr(text, part);
    return found ? (long long)(found - text) : -1;
}

long long axms_str_count(const char* text, const char* part, int line) {
    const size_t size = strlen(part);
    if (!size) {
        axms_fail(line, "COUNT() needs a non-empty STR");
        return 0;
    }
    long long count = 0;
    for (const char* at = text; (at = strstr(at, part)) != NULL; at += size) ++count;
    return count;
}

int axms_str_starts_with(const char* text, const char* part) {
    return strncmp(text, part, strlen(part)) == 0;
}

int axms_str_ends_with(const char* text, const char* part) {
    const size_t size = strlen(text), end = strlen(part);
    return end <= size && memcmp(text + size - end, part, end) == 0;
}

char* axms_str_slice(const char* text, long long start, long long end, int line) {
    if (start < 0 || end < start || end > axms_str_length(text)) {
        axms_fail(line, "SLICE() range is out of bounds");
        return NULL;
    }
    return copy_part(text + start, (size_t)(end - start));
}

static void push_text(AxList* list, const char* text, size_t length) {
    char* copy = copy_part(text, length);
    memcpy(axms_list_push(list), &copy, sizeof copy);
}

AxList* axms_str_split(const char* text, const char* separator, int line) {
    const size_t size = strlen(separator);
    if (!size) {
        axms_fail(line, "SPLIT() needs a non-empty separator");
        return NULL;
    }
    AxList* list = axms_list_new("s", 0);
    const char* at;
    while ((at = strstr(text, separator)) != NULL) {
        push_text(list, text, (size_t)(at - text));
        text = at + size;
    }
    push_text(list, text, strlen(text));
    return list;
}

char* axms_str_replace(const char* text, const char* old, const char* replacement, int line) {
    const size_t size = strlen(old);
    if (!size) {
        axms_fail(line, "REPLACE() needs a non-empty STR to look for");
        return NULL;
    }
    Text out = {NULL, 0, 0};
    add(&out, "");
    const char* at;
    while ((at = strstr(text, old)) != NULL) {
        char* before = copy_part(text, (size_t)(at - text));
        add(&out, before);
        free(before);
        add(&out, replacement);
        text = at + size;
    }
    add(&out, text);
    return out.text;
}

char* axms_str_repeat(const char* text, long long times, int line) {
    const size_t size = strlen(text);
    if (times < 0) {
        axms_fail(line, "REPEAT() count cannot be negative");
        return NULL;
    }
    if (size && (unsigned long long)times > (SIZE_MAX - 1) / size) {
        axms_fail(line, "REPEAT() result is too large");
        return NULL;
    }
    char* result = checked(malloc(size * (size_t)times + 1));
    for (long long i = 0; size && i < times; ++i) memcpy(result + (size_t)i * size, text, size);
    result[size * (size_t)times] = '\0';
    return result;
}

static char* change_case(const char* text, char from, char to) {
    char* result = axms_str_copy(text);
    for (char* c = result; *c; ++c)
        if (*c >= from && *c <= from + 25) *c = (char)(*c - from + to);
    return result;
}

char* axms_str_upper(const char* text) { return change_case(text, 'a', 'A'); }
char* axms_str_lower(const char* text) { return change_case(text, 'A', 'a'); }

char* axms_str_trim(const char* text) {
    const char* blanks = " \t\r\n";
    text += strspn(text, blanks);
    size_t length = strlen(text);
    while (length && strchr(blanks, text[length - 1])) --length;
    return copy_part(text, length);
}

/* by character, so UTF-8 text stays valid */
char* axms_str_reverse(const char* text) {
    size_t end = strlen(text), out = 0;
    char* result = checked(malloc(end + 1));
    while (end) {
        size_t start = end - 1;
        while (start && ((unsigned char)text[start] & 0xC0) == 0x80) --start;
        memcpy(result + out, text + start, end - start);
        out += end - start;
        end = start;
    }
    result[out] = '\0';
    return result;
}

/* ---------- LIST methods ---------- */
static char* item_at(const AxList* list, long long index) {
    return list->items + index * list->size;
}

long long axms_list_find(const AxList* list, const void* needle) {
    for (long long i = 0; i < list->length; ++i)
        if (equal_values(item_at(list, i), needle, list->type)) return i;
    return -1;
}

long long axms_list_count(const AxList* list, const void* needle) {
    long long count = 0;
    for (long long i = 0; i < list->length; ++i)
        count += equal_values(item_at(list, i), needle, list->type) != 0;
    return count;
}

/* makes room at 'index' and returns where the new item goes */
void* axms_list_insert(AxList* list, long long index, int line) {
    if (index < 0 || index > list->length) {
        axms_fail(line, "List index out of range");
        return NULL;
    }
    axms_list_push(list);
    memmove(item_at(list, index + 1), item_at(list, index),
            (size_t)((list->length - 1 - index) * list->size));
    return item_at(list, index);
}

void axms_list_remove(AxList* list, long long index, int line) {
    if (!axms_list_at(list, index, line)) return;
    drop_value(item_at(list, index), list->type);
    memmove(item_at(list, index), item_at(list, index + 1),
            (size_t)((list->length - 1 - index) * list->size));
    --list->length;
}

AxList* axms_list_slice(const AxList* from, long long start, long long end, int line) {
    if (start < 0 || end < start || end > from->length) {
        axms_fail(line, "SLICE() range is out of bounds");
        return NULL;
    }
    AxList* list = axms_list_new(from->type, end - start);
    memcpy(list->items, item_at(from, start), (size_t)((end - start) * from->size));
    for (long long i = 0; i < list->length; ++i) own_value(item_at(list, i), list->type);
    return list;
}

void axms_list_extend(AxList* list, const AxList* from) {
    AxList* copy = axms_list_copy(from); /* 'from' may be 'list' itself */
    for (long long i = 0; i < copy->length; ++i)
        memcpy(axms_list_push(list), item_at(copy, i), (size_t)copy->size);
    copy->length = 0; /* the items now belong to 'list' */
    axms_list_free(copy);
}

void axms_list_clear(AxList* list) {
    for (long long i = 0; i < list->length; ++i) drop_value(item_at(list, i), list->type);
    list->length = 0;
}

static void swap_items(AxList* list, long long a, long long b) {
    char temporary[32];
    char* buffer = (size_t)list->size <= sizeof temporary ? temporary
                                                          : checked(malloc((size_t)list->size));
    memcpy(buffer, item_at(list, a), (size_t)list->size);
    memmove(item_at(list, a), item_at(list, b), (size_t)list->size);
    memcpy(item_at(list, b), buffer, (size_t)list->size);
    if (buffer != temporary) free(buffer);
}

void axms_list_reverse(AxList* list) {
    for (long long i = 0, j = list->length - 1; i < j; ++i, --j) swap_items(list, i, j);
}

#define ORDER(T) \
    { const T x = *(const T*)a, y = *(const T*)b; return (x > y) - (x < y); }

static const char* sort_type; /* qsort passes no context */

static int compare_items(const void* a, const void* b) {
    switch (*sort_type) {
        case '1': ORDER(int8_t)
        case '2': ORDER(int16_t)
        case '4': case 'E': ORDER(int32_t)
        case '8': ORDER(int64_t)
        case 'B': case 'b': case 'c': ORDER(uint8_t)
        case 'H': ORDER(uint16_t)
        case 'I': ORDER(uint32_t)
        case 'Q': ORDER(uint64_t)
        case 'f': ORDER(float)
        case 'd': ORDER(double)
        default: return strcmp(*(char* const*)a, *(char* const*)b);
    }
}

void axms_list_sort(AxList* list) {
    sort_type = list->type;
    qsort(list->items, (size_t)list->length, (size_t)list->size, compare_items);
}

char* axms_list_join(const AxList* list, const char* separator) {
    Text out = {NULL, 0, 0};
    add(&out, "");
    for (long long i = 0; i < list->length; ++i) {
        if (i) add(&out, separator);
        add(&out, *(char* const*)item_at(list, i));
    }
    return out.text;
}

/* ---------- @LOAD <random> ---------- */
static uint64_t random_state;
static int seeded;

void axms_seed(long long seed) {
    random_state = (uint64_t)seed;
    seeded = 1;
}

/* splitmix64 */
static uint64_t next_random(void) {
    if (!seeded) {
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        axms_seed((long long)((uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec) ^
                  (long long)(uintptr_t)&random_state);
    }
    uint64_t x = (random_state += 0x9E3779B97F4A7C15u);
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9u;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBu;
    return x ^ (x >> 31);
}

/* 0 to count-1 with equal chances; count 0 means the full 64 bits */
static uint64_t below(uint64_t count) {
    if (!count) return next_random();
    const uint64_t skip = (0 - count) % count;
    uint64_t x;
    do x = next_random();
    while (x < skip);
    return x % count;
}

long long axms_random(long long low, long long high, int is_signed, int line) {
    if (is_signed ? low > high : (uint64_t)low > (uint64_t)high) {
        axms_fail(line, "RANDOM() low is above high");
        return 0;
    }
    return (long long)((uint64_t)low + below((uint64_t)high - (uint64_t)low + 1));
}

double axms_random_float(void) { return (double)(next_random() >> 11) * 0x1.0p-53; }

double axms_random_range(double low, double high, int line) {
    if (!(low <= high)) {
        axms_fail(line, "RANDOM_FLOAT() low is above high");
        return 0;
    }
    return low + axms_random_float() * (high - low);
}

int axms_random_bool(void) { return (int)(next_random() >> 63); }
int axms_chance(double probability) { return axms_random_float() < probability; }

void* axms_list_choice(AxList* list, int line) {
    if (!list->length) {
        axms_fail(line, "CHOICE() from an empty list");
        return NULL;
    }
    return item_at(list, (long long)below((uint64_t)list->length));
}

char axms_str_choice(const char* text, int line) {
    const long long length = axms_str_length(text);
    if (!length) {
        axms_fail(line, "CHOICE() from an empty STR");
        return 0;
    }
    return axms_str_at(text, (long long)below((uint64_t)length), line);
}

void axms_list_shuffle(AxList* list) {
    for (long long i = list->length - 1; i > 0; --i)
        swap_items(list, i, (long long)below((uint64_t)i + 1));
}

/* 'count' different positions, in random order */
AxList* axms_list_sample(const AxList* from, long long count, int line) {
    if (count < 0 || count > from->length) {
        axms_fail(line, "SAMPLE() size is out of range");
        return NULL;
    }
    AxList* list = axms_list_copy(from);
    for (long long i = 0; i < count; ++i)
        swap_items(list, i, i + (long long)below((uint64_t)(list->length - i)));
    for (long long i = count; i < list->length; ++i) drop_value(item_at(list, i), list->type);
    list->length = count;
    return list;
}

/* ---------- @LOAD <math> ---------- */
static double domain(int good, double result, int line, const char* message) {
    if (good) return result;
    axms_fail(line, message);
    return 0;
}

double axms_math_sqrt(double x, int line) {
    return domain(x >= 0, sqrt(x), line, "SQRT() of a negative number");
}
double axms_math_asin(double x, int line) {
    return domain(x >= -1 && x <= 1, asin(x), line, "ASIN() needs -1.0 to 1.0");
}
double axms_math_acos(double x, int line) {
    return domain(x >= -1 && x <= 1, acos(x), line, "ACOS() needs -1.0 to 1.0");
}
double axms_math_log(double x, int line) {
    return domain(x > 0, log(x), line, "LOG() needs a positive number");
}
double axms_math_log2(double x, int line) {
    return domain(x > 0, log2(x), line, "LOG2() needs a positive number");
}
double axms_math_log10(double x, int line) {
    return domain(x > 0, log10(x), line, "LOG10() needs a positive number");
}
double axms_math_cbrt(double x) { return cbrt(x); }
double axms_math_hypot(double x, double y) { return hypot(x, y); }
double axms_math_floor(double x) { return floor(x); }
double axms_math_ceil(double x) { return ceil(x); }
double axms_math_round(double x) { return round(x); }
double axms_math_trunc(double x) { return trunc(x); }
double axms_math_sin(double x) { return sin(x); }
double axms_math_cos(double x) { return cos(x); }
double axms_math_tan(double x) { return tan(x); }
double axms_math_atan(double x) { return atan(x); }
double axms_math_atan2(double y, double x) { return atan2(y, x); }
double axms_math_exp(double x) { return exp(x); }
double axms_math_pow(double x, double y) { return pow(x, y); }

/* integers arrive widened to 64 bits; 'largest' is the limit of their type */
static uint64_t magnitude(long long value, int is_signed) {
    return is_signed && value < 0 ? 0 - (uint64_t)value : (uint64_t)value;
}

static uint64_t gcd(uint64_t a, uint64_t b) {
    while (b) {
        const uint64_t rest = a % b;
        a = b;
        b = rest;
    }
    return a;
}

static long long fitted(uint64_t result, int too_big, uint64_t largest, int line,
                        const char* message) {
    if (!too_big && result <= largest) return (long long)result;
    axms_fail(line, message);
    return 0;
}

long long axms_gcd(long long a, long long b, uint64_t largest, int is_signed, int line) {
    return fitted(gcd(magnitude(a, is_signed), magnitude(b, is_signed)), 0, largest, line,
                  "GCD() overflow");
}

long long axms_lcm(long long a, long long b, uint64_t largest, int is_signed, int line) {
    const uint64_t x = magnitude(a, is_signed), y = magnitude(b, is_signed);
    if (!x || !y) return 0;
    uint64_t result = 0;
    const int too_big = __builtin_mul_overflow(x / gcd(x, y), y, &result);
    return fitted(result, too_big, largest, line, "LCM() overflow");
}

long long axms_pow_int(long long base, long long exponent, uint64_t largest, int is_signed,
                       int line) {
    if (is_signed && exponent < 0) {
        axms_fail(line, "POW() of integers needs an exponent of 0 or more");
        return 0;
    }
    const int negative = is_signed && base < 0 && (exponent & 1);
    uint64_t factor = magnitude(base, is_signed), result = 1;
    int too_big = 0;
    for (uint64_t left = (uint64_t)exponent; left && !too_big;) {
        if (left & 1) too_big |= __builtin_mul_overflow(result, factor, &result);
        left >>= 1;
        if (left) too_big |= __builtin_mul_overflow(factor, factor, &factor);
    }
    /* the smallest signed value is one further from 0 than the largest */
    const long long value =
        fitted(result, too_big, largest + (negative ? 1 : 0), line, "POW() overflow");
    return negative ? (long long)(0 - (uint64_t)value) : value;
}

/* ---------- @LOAD <file> ---------- */
static void file_fail(int line, const char* what, const char* path, const char* why) {
    Text out = {NULL, 0, 0};
    add(&out, "cannot ");
    add(&out, what);
    add(&out, " '");
    add(&out, path);
    add(&out, "': ");
    add(&out, why);
    axms_fail(line, out.text);
    free(out.text);
}

/* the system's reason; read errno before anything can change it */
static void system_fail(int line, const char* what, const char* path) {
    file_fail(line, what, path, strerror(errno));
}

/* the whole content of a regular file, with '*size' bytes plus a final 0 */
static char* slurp(const char* path, size_t* size, int line) {
    struct stat info;
    if (stat(path, &info) != 0) {
        system_fail(line, "read", path);
        return NULL;
    }
    if (!S_ISREG(info.st_mode)) {
        file_fail(line, "read", path, "not a regular file");
        return NULL;
    }
    FILE* file = fopen(path, "rb");
    if (!file) {
        system_fail(line, "read", path);
        return NULL;
    }
    size_t length = 0, capacity = 4096, got;
    char* data = checked(malloc(capacity));
    while ((got = fread(data + length, 1, capacity - length - 1, file)) > 0) {
        length += got;
        if (length + 1 == capacity) data = checked(realloc(data, capacity *= 2));
    }
    if (ferror(file)) {
        system_fail(line, "read", path);
        fclose(file);
        free(data);
        return NULL;
    }
    fclose(file);
    data[length] = '\0';
    *size = length;
    return data;
}

char* axms_file_read(const char* path, int line) {
    size_t size;
    char* data = slurp(path, &size, line);
    if (data && strlen(data) != size) {
        free(data);
        file_fail(line, "read", path, "it holds a zero byte, so it is not a text file");
        return NULL;
    }
    return data;
}

/* lines end with \n or \r\n; a final line break adds no empty line */
AxList* axms_file_read_lines(const char* path, int line) {
    char* data = axms_file_read(path, line);
    if (!data) return NULL;
    AxList* list = axms_list_new("s", 0);
    for (const char* at = data; *at;) {
        const size_t length = strcspn(at, "\n");
        const int windows = length && at[length - 1] == '\r';
        push_text(list, at, length - (size_t)windows);
        at += length + (at[length] == '\n');
    }
    free(data);
    return list;
}

char* axms_file_read_line(const char* path, long long index, int line) {
    AxList* list = axms_file_read_lines(path, line);
    if (!list) return NULL;
    char* result = NULL;
    if (index < 0 || index >= list->length)
        file_fail(line, "read", path, "there is no line at that position");
    else
        result = axms_str_copy(*(char**)item_at(list, index));
    axms_list_free(list);
    return result;
}

long long axms_file_count_lines(const char* path, int line) {
    AxList* list = axms_file_read_lines(path, line);
    if (!list) return 0;
    const long long count = list->length;
    axms_list_free(list);
    return count;
}

int axms_file_file_has(const char* path, const char* part, int line) {
    char* data = axms_file_read(path, line);
    const int found = data && strstr(data, part) != NULL;
    free(data);
    return found;
}

static void put(const char* path, const char* mode, const char* text, const char* end,
                int line) {
    FILE* file = fopen(path, mode);
    if (!file) {
        system_fail(line, "write", path);
        return;
    }
    const int bad = fputs(text, file) == EOF || fputs(end, file) == EOF;
    if (fclose(file) != 0 || bad) system_fail(line, "write", path);
}

void axms_file_write(const char* path, const char* text, int line) {
    put(path, "wb", text, "", line);
}
void axms_file_append(const char* path, const char* text, int line) {
    put(path, "ab", text, "", line);
}
void axms_file_append_line(const char* path, const char* text, int line) {
    put(path, "ab", text, "\n", line);
}

void axms_file_write_lines(const char* path, const AxList* lines, int line) {
    FILE* file = fopen(path, "wb");
    if (!file) {
        system_fail(line, "write", path);
        return;
    }
    int bad = 0;
    for (long long i = 0; i < lines->length; ++i)
        bad |= fputs(*(char* const*)item_at(lines, i), file) == EOF || fputc('\n', file) == EOF;
    if (fclose(file) != 0 || bad) system_fail(line, "write", path);
}

/* returns how many were replaced; the file is only written when there are some */
long long axms_file_replace_in_file(const char* path, const char* old, const char* replacement,
                                    int line) {
    if (!*old) {
        file_fail(line, "replace in", path, "the STR to look for is empty");
        return 0;
    }
    char* data = axms_file_read(path, line);
    if (!data) return 0;
    const long long count = axms_str_count(data, old, line);
    if (count) {
        char* changed = axms_str_replace(data, old, replacement, line);
        put(path, "wb", changed, "", line);
        free(changed);
    }
    free(data);
    return count;
}

int axms_file_exists(const char* path, int line) {
    (void)line;
    struct stat info;
    return stat(path, &info) == 0;
}
int axms_file_is_file(const char* path, int line) {
    (void)line;
    struct stat info;
    return stat(path, &info) == 0 && S_ISREG(info.st_mode);
}
int axms_file_is_dir(const char* path, int line) {
    (void)line;
    struct stat info;
    return stat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

long long axms_file_size(const char* path, int line) {
    struct stat info;
    if (stat(path, &info) != 0) {
        system_fail(line, "get the size of", path);
        return 0;
    }
    if (!S_ISREG(info.st_mode)) {
        file_fail(line, "get the size of", path, "not a regular file");
        return 0;
    }
    return (long long)info.st_size;
}

/* seconds since 1970 */
long long axms_file_modified(const char* path, int line) {
    struct stat info;
    if (stat(path, &info) != 0) {
        system_fail(line, "check", path);
        return 0;
    }
    return (long long)info.st_mtime;
}

/* creates an empty file, or only updates the time of an existing one */
void axms_file_touch(const char* path, int line) {
    if (utime(path, NULL) == 0) return;
    FILE* file = errno == ENOENT ? fopen(path, "ab") : NULL;
    if (!file || fclose(file) != 0) system_fail(line, "touch", path);
}

void axms_file_delete(const char* path, int line) {
    if (unlink(path) != 0) system_fail(line, "delete", path);
}

static int copy_content(const char* from, const char* to, int line) {
    struct stat source, target;
    if (stat(from, &source) == 0 && stat(to, &target) == 0 && source.st_dev == target.st_dev &&
        source.st_ino == target.st_ino) {
        file_fail(line, "copy", from, "source and destination are the same file");
        return 0;
    }
    size_t size; /* bytes are copied as they are, so any file works */
    char* data = slurp(from, &size, line);
    if (!data) return 0;
    FILE* file = fopen(to, "wb");
    int good = file != NULL;
    if (file) {
        good = fwrite(data, 1, size, file) == size;
        good = fclose(file) == 0 && good;
    }
    if (!good) system_fail(line, "write", to);
    free(data);
    return good;
}

void axms_file_copy(const char* from, const char* to, int line) { copy_content(from, to, line); }

void axms_file_move(const char* from, const char* to, int line) {
    if (rename(from, to) == 0) return;
    if (errno != EXDEV) { /* another disk: copy, then delete */
        system_fail(line, "move", from);
        return;
    }
    if (copy_content(from, to, line) && unlink(from) != 0) system_fail(line, "delete", from);
}

void axms_file_make_dir(const char* path, int line) {
    if (mkdir(path, 0777) != 0) system_fail(line, "create folder", path);
}

/* creates the missing parents too, and accepts a folder that already exists */
void axms_file_make_dirs(const char* path, int line) {
    char* part = axms_str_copy(path);
    for (char* at = part + (*part != '\0');; ++at) {
        if (*at != '/' && *at != '\0') continue;
        const char saved = *at;
        *at = '\0';
        if (*part && mkdir(part, 0777) != 0 && errno != EEXIST) break;
        *at = saved;
        if (!saved) break;
    }
    free(part);
    struct stat info;
    if (stat(path, &info) != 0 || !S_ISDIR(info.st_mode))
        file_fail(line, "create folder", path, "a part of it cannot be created");
}

void axms_file_remove_dir(const char* path, int line) {
    if (rmdir(path) != 0) system_fail(line, "remove folder", path);
}

static char* join(const char* folder, const char* name) {
    const size_t size = strlen(folder);
    if (*name == '/' || !size) return axms_str_copy(name);
    if (folder[size - 1] == '/') return axms_str_concat(folder, name);
    char* with_slash = axms_str_concat(folder, "/");
    char* result = axms_str_concat(with_slash, name);
    free(with_slash);
    return result;
}

/* adds the names in 'path'; with 'deep', the files in every folder below it */
static int collect(AxList* list, const char* path, const char* prefix, int deep, int line) {
    DIR* folder = opendir(path);
    if (!folder) {
        system_fail(line, "list", path);
        return 0;
    }
    int good = 1;
    struct dirent* entry;
    while (good && (entry = readdir(folder)) != NULL) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        char* full = join(path, entry->d_name);
        char* name = join(prefix, entry->d_name);
        struct stat info;
        /* lstat: links are listed, not followed, so there are no cycles */
        if (deep && lstat(full, &info) == 0 && S_ISDIR(info.st_mode))
            good = collect(list, full, name, deep, line);
        else
            push_text(list, name, strlen(name));
        free(full);
        free(name);
    }
    closedir(folder);
    return good;
}

static AxList* listing(const char* path, int deep, int line) {
    AxList* list = axms_list_new("s", 0);
    if (!collect(list, path, "", deep, line)) {
        axms_list_free(list);
        return NULL;
    }
    axms_list_sort(list);
    return list;
}

AxList* axms_file_list_dir(const char* path, int line) { return listing(path, 0, line); }
AxList* axms_file_list_tree(const char* path, int line) { return listing(path, 1, line); }

char* axms_file_current_dir(int line) {
    size_t size = 256;
    char* buffer = checked(malloc(size));
    while (!getcwd(buffer, size)) {
        if (errno != ERANGE) {
            system_fail(line, "find", "the current folder");
            free(buffer);
            return NULL;
        }
        buffer = checked(realloc(buffer, size *= 2));
    }
    return buffer;
}

char* axms_file_join_path(const char* folder, const char* name, int line) {
    (void)line;
    return join(folder, name);
}

/* the part after the last '/', ignoring slashes at the end */
static const char* last_name(const char* path, size_t* length) {
    size_t end = strlen(path);
    while (end > 1 && path[end - 1] == '/') --end;
    size_t start = end;
    while (start && path[start - 1] != '/') --start;
    if (start == end && end) start = end - 1; /* the path is "/" */
    *length = end - start;
    return path + start;
}

/* where the extension starts; a leading dot, as in ".env", is part of the name */
static size_t dot_of(const char* name, size_t length) {
    for (size_t i = length; i > 1; --i)
        if (name[i - 1] == '.') return (i == length && length == 2 && name[0] == '.') ? length : i - 1;
    return length;
}

char* axms_file_base_name(const char* path, int line) {
    (void)line;
    size_t length;
    const char* name = last_name(path, &length);
    return copy_part(name, length);
}

char* axms_file_stem(const char* path, int line) {
    (void)line;
    size_t length;
    const char* name = last_name(path, &length);
    return copy_part(name, dot_of(name, length));
}

char* axms_file_extension(const char* path, int line) {
    (void)line;
    size_t length;
    const char* name = last_name(path, &length);
    const size_t dot = dot_of(name, length);
    return copy_part(name + dot, length - dot);
}

char* axms_file_dir_name(const char* path, int line) {
    (void)line;
    size_t length;
    size_t end = (size_t)(last_name(path, &length) - path);
    while (end > 1 && path[end - 1] == '/') --end;
    if (!end) return axms_str_copy(*path == '/' ? "/" : ".");
    return copy_part(path, end);
}

char* axms_file_absolute_path(const char* path, int line) {
    if (*path == '/') return axms_str_copy(path);
    char* here = axms_file_current_dir(line);
    if (!here) return NULL;
    char* result = join(here, path);
    free(here);
    return result;
}

/* ---------- ordering LISTs ---------- */
static int compare_values(const void* a, const void* b, const char* type);

int axms_list_compare(const AxList* a, const AxList* b) {
    for (long long i = 0; i < a->length && i < b->length; ++i) {
        const int order = compare_values(a->items + i * a->size, b->items + i * b->size, a->type);
        if (order) return order;
    }
    return (a->length > b->length) - (a->length < b->length);
}

static int compare_values(const void* a, const void* b, const char* type) {
    if (*type == 'L') return axms_list_compare(*(AxList* const*)a, *(AxList* const*)b);
    sort_type = type;
    const int order = compare_items(a, b);
    return (order > 0) - (order < 0);
}

/* ---------- DICT methods ---------- */
AxList* axms_dict_values(const AxDict* dict) {
    AxList* list = axms_list_new(dict->value_type, dict->length);
    for (long long i = 0; i < dict->length; ++i) {
        void* item = item_at(list, i);
        memcpy(item, dict->entries[i].value, (size_t)list->size);
        own_value(item, list->type);
    }
    return list;
}

void axms_dict_clear(AxDict* dict) {
    for (long long i = 0; i < dict->length; ++i) {
        drop_value(&dict->entries[i].key, dict->key_type);
        drop_value(dict->entries[i].value, dict->value_type);
    }
    dict->length = 0;
    reindex(dict);
}

/* ---------- @LOAD <system> ---------- */
char* axms_input(const char* prompt, int line) {
    fputs(prompt, stdout);
    fflush(stdout);
    char* text = NULL;
    size_t room = 0;
    ssize_t length = getline(&text, &room, stdin);
    if (length < 0) {
        free(text);
        axms_fail(line, "INPUT() reached the end of the input");
        return NULL;
    }
    while (length && (text[length - 1] == '\n' || text[length - 1] == '\r')) text[--length] = '\0';
    return text;
}

void axms_exit(long long code) {
    fflush(stdout);
    exit((int)code);
}

void axms_assert_failed(int line, const char* message) {
    char* text = axms_str_concat(*message ? "assertion failed: " : "assertion failed", message);
    axms_fail(line, text);
    free(text);
}

/* ---------- @LOAD <regex>: POSIX extended patterns ---------- */
static int compile_pattern(regex_t* regex, const char* pattern, int line) {
    if (regcomp(regex, pattern, REG_EXTENDED) == 0) return 1;
    axms_fail(line, "invalid regex pattern");
    return 0;
}

int axms_regex_match(const char* text, const char* pattern, int line) {
    regex_t regex;
    if (!compile_pattern(&regex, pattern, line)) return 0;
    const int found = regexec(&regex, text, 0, NULL, 0) == 0;
    regfree(&regex);
    return found;
}

/* walks the non-overlapping matches; returns the next position, or NULL at the end */
static const char* next_match(const regex_t* regex, const char* start, const char* at,
                              regmatch_t* found, size_t count) {
    if (regexec(regex, at, count, found, at == start ? 0 : REG_NOTBOL) != 0) return NULL;
    return at + found[0].rm_so;
}

AxList* axms_regex_find(const char* text, const char* pattern, int line) {
    regex_t regex;
    if (!compile_pattern(&regex, pattern, line)) return NULL;
    AxList* list = axms_list_new("s", 0);
    regmatch_t found[1];
    const char* at = text;
    const char* match;
    while ((match = next_match(&regex, text, at, found, 1)) != NULL) {
        const size_t size = (size_t)(found[0].rm_eo - found[0].rm_so);
        push_text(list, match, size);
        if (size) at = match + size;
        else if (*match) at = match + 1;
        else break;
    }
    regfree(&regex);
    return list;
}

/* the whole first match, then each ( ) group; empty when nothing matches */
AxList* axms_regex_groups(const char* text, const char* pattern, int line) {
    regex_t regex;
    if (!compile_pattern(&regex, pattern, line)) return NULL;
    AxList* list = axms_list_new("s", 0);
    const size_t count = regex.re_nsub + 1;
    regmatch_t* found = checked(malloc(count * sizeof *found));
    if (regexec(&regex, text, count, found, 0) == 0)
        for (size_t i = 0; i < count; ++i) {
            if (found[i].rm_so < 0) push_text(list, "", 0);
            else push_text(list, text + found[i].rm_so, (size_t)(found[i].rm_eo - found[i].rm_so));
        }
    free(found);
    regfree(&regex);
    return list;
}

static void add_part(Text* out, const char* text, size_t length) {
    char* part = copy_part(text, length);
    add(out, part);
    free(part);
}

/* \1 to \9 in the replacement stand for the groups, \0 for the whole match */
char* axms_regex_replace(const char* text, const char* pattern, const char* with, int line) {
    regex_t regex;
    if (!compile_pattern(&regex, pattern, line)) return NULL;
    Text out = {NULL, 0, 0};
    add(&out, "");
    regmatch_t found[10];
    const char* at = text;
    const char* match;
    while ((match = next_match(&regex, text, at, found, 10)) != NULL) {
        const size_t size = (size_t)(found[0].rm_eo - found[0].rm_so);
        add_part(&out, at, (size_t)(match - at));
        for (const char* c = with; *c; ++c) {
            if (*c == '\\' && c[1] >= '0' && c[1] <= '9') {
                const regmatch_t group = found[*++c - '0'];
                if (group.rm_so >= 0)
                    add_part(&out, at + group.rm_so, (size_t)(group.rm_eo - group.rm_so));
            } else {
                add_part(&out, c, 1);
            }
        }
        if (size) {
            at = match + size;
        } else if (*match) { /* an empty match: keep one byte and go on */
            add_part(&out, match, 1);
            at = match + 1;
        } else {
            at = match;
            break;
        }
    }
    add(&out, at);
    regfree(&regex);
    return out.text;
}