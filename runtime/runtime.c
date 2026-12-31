/* runtime/runtime.c - functions linked into every compiled AXM Static program */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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

static void print_real(double value, int single) {
    char text[64];
    if (isnan(value) || isinf(value)) {
        printf("%g", value);
        return;
    }
    const double size = fabs(value);
    if (value == 0.0 || (size >= 1e-4 && size < 1e16)) {
        for (int digits = 1; digits <= 21; ++digits) {
            snprintf(text, sizeof text, "%.*f", digits, value);
            if (same(text, value, single)) break;
        }
    } else {
        for (int digits = 1; digits <= 17; ++digits) {
            snprintf(text, sizeof text, "%.*g", digits, value);
            if (same(text, value, single)) break;
        }
    }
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

/* ---------- LIST ---------- */
/* every variable owns its own list; the compiled program frees it */
typedef struct {
    long long length;
    long long capacity;
    long long size; /* bytes per item */
    char* items;
} AxList;

static void* checked(void* memory) {
    if (!memory) {
        fflush(stdout);
        fputs("[AXIOM] Error: out of memory\n", stderr);
        exit(1);
    }
    return memory;
}

AxList* axms_list_new(long long size, long long length) {
    AxList* list = checked(malloc(sizeof *list));
    list->length = length;
    list->capacity = length > 4 ? length : 4;
    list->size = size;
    list->items = checked(malloc((size_t)(list->capacity * size)));
    return list;
}

/* NULL stays NULL */
AxList* axms_list_copy(const AxList* from) {
    if (!from) return NULL;
    AxList* list = axms_list_new(from->size, from->length);
    memcpy(list->items, from->items, (size_t)(from->length * from->size));
    return list;
}

void axms_list_free(AxList* list) {
    if (!list) return;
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