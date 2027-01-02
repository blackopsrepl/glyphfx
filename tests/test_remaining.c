// Remaining must draw exactly what removal from a shifted array draws.
#include <string.h>

#include "testutil.h"
#include "utils/remaining.h"
#include "utils/rng.h"

int main(void) {
    static const size_t sizes[] = {0, 1, 2, 3, 7, 8, 9, 63, 64, 65, 1000};
    Rng rng = rng_seeded(7);
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        size_t n = sizes[s];
        size_t model[1000];
        for (size_t i = 0; i < n; i++) {
            model[i] = i;
        }
        Remaining r;
        remaining_init(&r, n);
        for (size_t left = n; left > 0; left--) {
            CHECK_EQ_INT(r.len, left);
            size_t index = rng_choice_index(&rng, left);
            size_t expected = model[index];
            memmove(&model[index], &model[index + 1], (left - index - 1) * sizeof(model[0]));
            CHECK_EQ_INT(remaining_take(&r, index), expected);
        }
        CHECK_EQ_INT(r.len, 0);
        remaining_free(&r);
    }

    // rng_chance must decide as rng_random(rng) < chance does.
    static const double chances[] = {-1.0, 0.0, 1e-300, 1e-17, 0.001, 0.005, 0.1, 1.0 / 3.0, 0.5, 0.999999, 1.0, 2.0};
    for (size_t c = 0; c < sizeof(chances) / sizeof(chances[0]); c++) {
        Rng a = rng_seeded(11);
        Rng b = rng_seeded(11);
        uint64_t limit = rng_chance_limit(chances[c]);
        for (int i = 0; i < 20000; i++) {
            CHECK((rng_random(&a) < chances[c]) == rng_chance(&b, limit));
        }
    }
    return test_summary("test_remaining");
}
