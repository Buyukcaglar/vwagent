/* minimal test harness for the host C tests */
#ifndef VWA_T_H
#define VWA_T_H
#include <stdio.h>
#include <string.h>
static int t_fail, t_pass;
#define CHECK(c) do { if (c) t_pass++; else { t_fail++; fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); if (_a == _b) t_pass++; else { t_fail++; \
    fprintf(stderr, "%s:%d: %s == %s failed: %lld != %lld\n", __FILE__, __LINE__, #a, #b, _a, _b); } } while (0)
#define CHECK_STR(a, b) do { const char *_a = (a), *_b = (b); if (!strcmp(_a, _b)) t_pass++; else { t_fail++; \
    fprintf(stderr, "%s:%d: \"%s\" != \"%s\"\n", __FILE__, __LINE__, _a, _b); } } while (0)
#define DONE() do { printf("%-18s %d passed, %d failed\n", strrchr(__FILE__, '/') ? strrchr(__FILE__, '/') + 1 : __FILE__, t_pass, t_fail); return t_fail ? 1 : 0; } while (0)
#endif
