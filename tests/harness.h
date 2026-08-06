/*
 * Minimal test harness.  A framework would be more machinery than this
 * project needs; what matters is that a failure names the file, the line and
 * the values involved.
 */
#ifndef ALIGNED_TEST_HARNESS_H
#define ALIGNED_TEST_HARNESS_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int t_failures;
static int t_checks;

#define CHECK(cond)                                                       \
    do {                                                                  \
        t_checks++;                                                       \
        if (!(cond)) {                                                    \
            t_failures++;                                                 \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n",                  \
                    __FILE__, __LINE__, #cond);                           \
        }                                                                 \
    } while (0)

#define CHECK_EQ_I(a, b)                                                  \
    do {                                                                  \
        t_checks++;                                                       \
        long long _a = (long long)(a), _b = (long long)(b);               \
        if (_a != _b) {                                                   \
            t_failures++;                                                 \
            fprintf(stderr, "%s:%d: %s == %s failed: %lld vs %lld\n",     \
                    __FILE__, __LINE__, #a, #b, _a, _b);                  \
        }                                                                 \
    } while (0)

#define CHECK_NEAR(a, b, tol)                                             \
    do {                                                                  \
        t_checks++;                                                       \
        double _a = (double)(a), _b = (double)(b), _t = (double)(tol);    \
        double _d = _a - _b;                                              \
        if (_d < 0) _d = -_d;                                             \
        if (!(_d <= _t)) {                                                \
            t_failures++;                                                 \
            fprintf(stderr, "%s:%d: %s ~= %s failed: %g vs %g (tol %g)\n",\
                    __FILE__, __LINE__, #a, #b, _a, _b, _t);              \
        }                                                                 \
    } while (0)

#define CHECK_OK(expr)                                                    \
    do {                                                                  \
        t_checks++;                                                       \
        int _rc = (expr);                                                 \
        if (_rc != ALIGNED_OK) {                                          \
            t_failures++;                                                 \
            fprintf(stderr, "%s:%d: %s failed: %s\n",                     \
                    __FILE__, __LINE__, #expr, aligned_strstatus(_rc));   \
        }                                                                 \
    } while (0)

#define TEST_MAIN_END()                                                   \
    do {                                                                  \
        if (t_failures) {                                                 \
            fprintf(stderr, "%d of %d checks failed\n", t_failures, t_checks); \
            return 1;                                                     \
        }                                                                 \
        fprintf(stderr, "%d checks passed\n", t_checks);                  \
        return 0;                                                         \
    } while (0)

#endif /* ALIGNED_TEST_HARNESS_H */
