/* runtime/runtime.c - functions linked into every compiled AXM Static program */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

void axms_begin(void) { fputs("[AXIOM] ", stdout); }
void axms_end(void) {
    putchar('\n');
    fflush(stdout);
}

void axms_int(long long value) { printf("%lld", value); }
void axms_bool(int value) { fputs(value ? "TRUE" : "FALSE", stdout); }
void axms_str(const char* value) { fputs(value, stdout); }

/* shortest text that reads back as the same number, always with a decimal point
   (very large and very small numbers use an exponent) */
void axms_float(double value) {
    char text[64];
    if (isnan(value) || isinf(value)) {
        printf("%g", value);
        return;
    }
    const double size = fabs(value);
    if (value == 0.0 || (size >= 1e-4 && size < 1e16)) {
        for (int digits = 1; digits <= 21; ++digits) {
            snprintf(text, sizeof text, "%.*f", digits, value);
            if (strtod(text, NULL) == value) break;
        }
    } else {
        for (int digits = 1; digits <= 17; ++digits) {
            snprintf(text, sizeof text, "%.*g", digits, value);
            if (strtod(text, NULL) == value) break;
        }
    }
    fputs(text, stdout);
}

void axms_fail(int line, const char* message) {
    fflush(stdout);
    fprintf(stderr, "[AXIOM] Error: %s (line %d)\n", message, line);
    exit(1);
}