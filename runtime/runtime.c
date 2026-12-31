/* runtime/runtime.c - functions linked into every compiled AXM Static program */
#include <errno.h>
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
        case '4': case 'I': case 'f': return 4;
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