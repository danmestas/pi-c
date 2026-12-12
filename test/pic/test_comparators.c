/* Unit tests for NaN-safe and overflow-safe qsort comparators across toolsearch, skills,
 * tui/atfile and compact. Includes the amalgamated pic-lib.c directly so the real static
 * comparators are tested without changing any visibility in src/. */
#include "pic-lib.c"

#include <assert.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static int tc_sgn(int v) { return (v > 0) - (v < 0); }

static void tc_check_swo(const void *base, size_t n, size_t sz, int (*fn)(const void *, const void *)) {
    const unsigned char *p = base;
    for (size_t i = 0; i < n; i++) {
        const void *a = p + i * sz;
        assert(fn(a, a) == 0);
        for (size_t j = 0; j < n; j++) {
            const void *b = p + j * sz;
            int ab = tc_sgn(fn(a, b));
            int ba = tc_sgn(fn(b, a));
            assert(ab == -ba);
            for (size_t k = 0; k < n; k++) {
                const void *c = p + k * sz;
                int bc = tc_sgn(fn(b, c));
                int ac = tc_sgn(fn(a, c));
                if (ab < 0 && bc < 0) {
                    assert(ac < 0);
                }
                if (ab == 0 && bc == 0) {
                    assert(ac == 0);
                }
                if (ab == 0) {
                    assert(ac == bc);
                }
                if (bc == 0) {
                    assert(ac == ab);
                }
            }
        }
    }
}

static void tc_test_toolsearch(void) {
    ts_match v[] = {
        {0, NAN, 1, 0},
        {1, -NAN, 1, 0},
        {2, 0.0, 1, 0},
        {3, -0.0, 1, 0},
        {4, 1.5, 1, 0},
        {5, INFINITY, 1, 0},
        {6, -INFINITY, 1, 0},
        {7, NAN, 1, 0},
        {8, 1.0, INT_MAX, 0},
        {9, 1.0, INT_MIN, 0},
        {10, 1.0, 0, INT_MAX},
        {11, 1.0, 0, INT_MIN},
    };
    size_t n = sizeof v / sizeof v[0];
    tc_check_swo(v, n, sizeof v[0], ts_by_rank);
    qsort(v, n, sizeof v[0], ts_by_rank);
    /* Higher exact first (INT_MAX before 0 before INT_MIN), then higher covered, then higher score,
     * with NaNs last in document (at) order. */
    assert(v[0].exact == INT_MAX && v[0].at == 10);
    assert(v[1].covered == INT_MAX && v[1].at == 8);
    assert(isinf(v[2].score) && v[2].score > 0 && v[2].at == 5);
    assert(v[3].score == 1.5 && v[3].at == 4);
    assert(v[4].score == 0.0 && v[4].at == 2);
    assert(v[5].score == 0.0 && v[5].at == 3);
    assert(isinf(v[6].score) && v[6].score < 0 && v[6].at == 6);
    assert(isnan(v[7].score) && v[7].at == 0);
    assert(isnan(v[8].score) && v[8].at == 1);
    assert(isnan(v[9].score) && v[9].at == 7);
    assert(v[10].covered == INT_MIN && v[10].at == 9);
    assert(v[11].exact == INT_MIN && v[11].at == 11);
    puts("ok toolsearch ts_by_rank NaN and overflow-safe ordering");
}

static void tc_test_skills(void) {
    sk_ranked v[] = {
        {0, NAN},
        {1, -NAN},
        {2, -INFINITY},
        {3, 0.0},
        {4, -0.0},
        {5, 2.5},
        {6, INFINITY},
        {7, NAN},
    };
    size_t n = sizeof v / sizeof v[0];
    tc_check_swo(v, n, sizeof v[0], sk_by_rank);
    qsort(v, n, sizeof v[0], sk_by_rank);
    /* Higher score first; NaNs deterministically last in skill-index order. */
    assert(isinf(v[0].score) && v[0].score > 0 && v[0].skill == 6);
    assert(v[1].score == 2.5 && v[1].skill == 5);
    assert(v[2].score == 0.0 && v[2].skill == 3);
    assert(v[3].score == 0.0 && v[3].skill == 4);
    assert(isinf(v[4].score) && v[4].score < 0 && v[4].skill == 2);
    assert(isnan(v[5].score) && v[5].skill == 0);
    assert(isnan(v[6].score) && v[6].skill == 1);
    assert(isnan(v[7].score) && v[7].skill == 7);
    puts("ok skills sk_by_rank NaN-safe ordering");
}

static void tc_test_atfile(void) {
    char p_a[] = "a", p_b[] = "b", p_c[] = "c", p_d[] = "d", p_e[] = "e", p_f[] = "f", p_g[] = "g", p_h[] = "h";
    char p_i[] = "i", p_j[] = "j";
    atfile_entry v[] = {
        {p_a, p_a, 0, 1, 10, NAN},
        {p_b, p_b, 0, 0, 10, NAN},
        {p_c, p_c, 0, 1, 10, -NAN},
        {p_d, p_d, 0, 1, 10, 0.0},
        {p_e, p_e, 0, 1, 10, -INFINITY},
        {p_f, p_f, 0, 1, 10, INFINITY},
        {p_g, p_g, 0, INT_MIN, INT_MAX, 1.0},
        {p_h, p_h, 0, INT_MAX, INT_MIN, 1.0},
        {p_i, p_i, 0, INT_MAX, 10, 0.0},
        {p_j, p_j, 0, INT_MIN, 10, 0.0},
    };
    size_t n = sizeof v / sizeof v[0];
    tc_check_swo(v, n, sizeof v[0], cmp);
    qsort(v, n, sizeof v[0], cmp);
    /* Higher rank first, then smaller fuzzy score with NaNs last, then shallower depth, then path. */
    assert(v[0].rank == INT_MAX && v[0].path == p_g);
    assert(isinf(v[1].fuzzy) && v[1].fuzzy < 0 && v[1].path == p_e);
    assert(v[2].fuzzy == 0.0 && v[2].depth == INT_MIN && v[2].path == p_j);
    assert(v[3].fuzzy == 0.0 && v[3].depth == 1 && v[3].path == p_d);
    assert(v[4].fuzzy == 0.0 && v[4].depth == INT_MAX && v[4].path == p_i);
    assert(isinf(v[5].fuzzy) && v[5].fuzzy > 0 && v[5].path == p_f);
    assert(isnan(v[6].fuzzy) && v[6].depth == 0 && v[6].path == p_b);
    assert(isnan(v[7].fuzzy) && v[7].depth == 1 && v[7].path == p_a);
    assert(isnan(v[8].fuzzy) && v[8].depth == 1 && v[8].path == p_c);
    assert(v[9].rank == INT_MIN && v[9].path == p_h);
    puts("ok tui/atfile cmp NaN and overflow-safe ordering");
}

static void tc_test_compact(void) {
    double v[] = {NAN, 3.0, -INFINITY, -NAN, 0.0, -0.0, -2.5, INFINITY, NAN, 1.0};
    size_t n = sizeof v / sizeof v[0];
    tc_check_swo(v, n, sizeof v[0], cmp_double);
    qsort(v, n, sizeof v[0], cmp_double);
    /* Ascending order with all NaNs sorted last. */
    assert(isinf(v[0]) && v[0] < 0);
    assert(v[1] == -2.5);
    assert(v[2] == 0.0 && v[3] == 0.0);
    assert(v[4] == 1.0);
    assert(v[5] == 3.0);
    assert(isinf(v[6]) && v[6] > 0);
    assert(isnan(v[7]) && isnan(v[8]) && isnan(v[9]));
    puts("ok compact cmp_double NaN-safe ordering");
}

int main(void) {
    tc_test_toolsearch();
    tc_test_skills();
    tc_test_atfile();
    tc_test_compact();
    puts("PASS: all NaN-safe and overflow-safe comparators");
    return 0;
}
