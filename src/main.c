#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include "utils/win32.h"
#else
#include <sys/ioctl.h>
#endif
#include <unistd.h>

#include "cli.h"
#include "effects/registry.h"
#include "engine/ctx.h"
#include "engine/terminal.h"
#include "utils/clock.h"
#include "utils/rng.h"
#include "utils/signals.h"
#include "utils/utf8.h"

static bool stream_is_console(FILE *f) {
#ifdef _WIN32
    return win32_is_console(f);
#else
    return isatty(f == stdout ? STDOUT_FILENO : STDIN_FILENO) != 0;
#endif
}

static char *read_all(FILE *f, size_t *out_len) {
    size_t cap = 4096;
    size_t len = 0;
    char *buf = malloc(cap);
    if (!buf) {
        return NULL;
    }
    for (;;) {
        if (len + 4096 > cap) {
            cap *= 2;
            char *grown = realloc(buf, cap);
            if (!grown) {
                free(buf);
                return NULL;
            }
            buf = grown;
        }
        size_t n = fread(buf + len, 1, cap - len, f);
        len += n;
        if (n == 0) {
            break;
        }
    }
    buf[len] = '\0';
    *out_len = len;
    return buf;
}

// Rust str::trim is Unicode-aware; whitespace-only input is rejected. This
// covers the Unicode White_Space codepoints that appear in practice.
static bool is_unicode_whitespace(uint32_t cp) {
    switch (cp) {
        case 0x09:
        case 0x0A:
        case 0x0B:
        case 0x0C:
        case 0x0D:
        case 0x20:
        case 0x85:
        case 0xA0:
        case 0x1680:
        case 0x2028:
        case 0x2029:
        case 0x202F:
        case 0x205F:
        case 0x3000:
            return true;
        default:
            return cp >= 0x2000 && cp <= 0x200A;
    }
}

static bool is_whitespace_only(const uint32_t *cps, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (!is_unicode_whitespace(cps[i])) {
            return false;
        }
    }
    return true;
}

static int run_m0_dump(const char *input, const CliConfig *cfg) {
    Terminal terminal;
    PreprocessError err;
    memset(&err, 0, sizeof(err));
    if (terminal_new(&terminal, input, &cfg->tc, &err) != 0) {
        if (err.status == PREPROCESS_UNSUPPORTED_ANSI) {
            fprintf(stderr, "Error: Unsupported ANSI sequence in input data: \"%s\"\n", err.sequence);
        } else {
            fprintf(stderr, "Error: %s\n", err.message[0] ? err.message : "failed to build canvas");
        }
        return 1;
    }
    size_t cells = (size_t)(terminal.map_right + 1) * (size_t)(terminal.map_top + 1);
    for (size_t i = 0; i < cells; i++) {
        CharId id = terminal.coord_map[i];
        if (id != CHAR_ID_NONE) {
            terminal_set_character_visibility(&terminal, id, true);
        }
    }
    const char *frame = terminal_get_formatted_output_string(&terminal);
    fputs(frame, stdout);
    fputc('\n', stdout);
    terminal_free(&terminal);
    return 0;
}

typedef struct {
    bool tty_output;
    bool parity_dump;
    bool virtual_clock;
    bool has_max_frames;
    uint64_t max_frames;
} PlayOptions;

// Runs one effect over the input to completion, rebuilding it when the
// terminal is resized, and returns the process exit code. The final engine is
// left to the process teardown.
static int play(const EffectEntry *entry, const void *effect_config, TerminalConfig config, const char *input,
                Rng rng, const PlayOptions *opts) {
    for (;;) {
        Effect *effect = entry->make(effect_config);
        if (!effect) {
            fputs("Error: failed to build effect.\n", stderr);
            return 1;
        }
        Clock clock = (opts->parity_dump || opts->virtual_clock) ? clock_virtual_with_frame_rate(config.frame_rate)
                                                                 : clock_real();
        EngineCtx ctx;
        PreprocessError pp_err;
        memset(&pp_err, 0, sizeof(pp_err));
        if (engine_ctx_init(&ctx, input, &config, rng, clock, &pp_err) != 0) {
            if (pp_err.status == PREPROCESS_UNSUPPORTED_ANSI) {
                fprintf(stderr, "Error: Unsupported ANSI sequence in input data: \"%s\"\n", pp_err.sequence);
            } else {
                fprintf(stderr, "Error: %s\n", pp_err.message[0] ? pp_err.message : "failed to build canvas");
            }
            effect->ops->destroy(effect);
            return 1;
        }
        if (opts->parity_dump) {
            int run_rc = effect_dump(effect, &ctx, opts->has_max_frames, opts->max_frames);
            if (run_rc != 0) {
                effect->ops->destroy(effect);
                engine_ctx_free(&ctx);
                fputs("Error: effect execution failed.\n", stderr);
                return 1;
            }
            // On success the process is exiting: skip the arena teardown, as
            // ttfx does; freeing tens of thousands of visuals is pure exit
            // latency.
            return 0;
        }
        RunOutcome outcome = RUN_COMPLETE;
        int run_rc = effect_run(effect, &ctx, opts->tty_output, &outcome);
        rng = ctx.rng;
        if (run_rc != 0) {
            effect->ops->destroy(effect);
            engine_ctx_free(&ctx);
            fputs("Error: effect execution failed.\n", stderr);
            return 1;
        }
        if (outcome == RUN_RESIZED) {
            // Rebuild in place: this engine is dropped normally.
            effect->ops->destroy(effect);
            engine_ctx_free(&ctx);
            config.reuse_canvas = false;
            continue;
        }
        // Final exit: leave the engine to the process teardown.
        return outcome == RUN_INTERRUPTED ? 1 : 0;
    }
}

// --- help ----------------------------------------------------------------

// The wordmark the Makefile's banner draws.
static const char LOGO[] =
    " ██████╗ ██╗  ██╗   ██╗██████╗ ██╗  ██╗███████╗██╗  ██╗\n"
    "██╔════╝ ██║  ╚██╗ ██╔╝██╔══██╗██║  ██║██╔════╝╚██╗██╔╝\n"
    "██║  ███╗██║   ╚████╔╝ ██████╔╝███████║█████╗   ╚███╔╝ \n"
    "██║   ██║██║    ╚██╔╝  ██╔═══╝ ██╔══██║██╔══╝   ██╔██╗ \n"
    "╚██████╔╝███████╗██║   ██║     ██║  ██║██║     ██╔╝ ██╗\n"
    " ╚═════╝ ╚══════╝╚═╝   ╚═╝     ╚═╝  ╚═╝╚═╝     ╚═╝  ╚═╝\n";
#define LOGO_COLS 55
#define LOGO_ROWS 6

// Colour and animation only for a person at a terminal that wants them:
// pipes, NO_COLOR, TERM=dumb and --no-color get plain text.
static CliStyle help_style(const CliConfig *cfg, int *cols, int *rows) {
    CliStyle style = {false, 0};
    *cols = 0;
    *rows = 0;
    if (!stream_is_console(stdout)) {
        return style;
    }
#if defined(_WIN32)
    int64_t wc = 0;
    int64_t wr = 0;
    if (win32_console_size(stdout, &wc, &wr)) {
        *cols = (int)wc;
        *rows = (int)wr;
    }
#else
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0) {
        *cols = ws.ws_col;
        *rows = ws.ws_row;
    }
#endif
    style.width = *cols > 0 ? (*cols < 100 ? *cols : 100) : 80;
    const char *no_color = getenv("NO_COLOR");
    const char *term = getenv("TERM");
    style.color = !(no_color && no_color[0]) && !(term && strcmp(term, "dumb") == 0) && !cfg->tc.no_color;
    return style;
}

// Draws the wordmark with glyphfx itself: the highlight effect, parsed by
// the same CLI from an argument list, sweeps it into the Makefile's emerald.
// Returns false when it was interrupted and the help should not follow.
static bool play_logo(const CliConfig *user) {
    char *argv[] = {"glyphfx", "--frame-rate", "120", "--xterm-colors", "highlight", "--highlight-width", "6",
                    "--final-gradient-stops", "10b981", "34d399", "2dd4bf", "--final-gradient-direction",
                    "horizontal"};
    int argc = (int)(sizeof(argv) / sizeof(argv[0]));
    if (!user->tc.xterm_colors) {
        // Keep --xterm-colors only when the user asked for it.
        memmove(&argv[3], &argv[4], sizeof(argv[0]) * (size_t)(argc - 4));
        argc--;
    }
    CliConfig cfg;
    if (cli_parse(argc, argv, &cfg) != 0 || !cfg.effect_entry) {
        return true;
    }
    const EffectEntry *entry = cfg.effect_entry;
    install_sigint_handler();
    install_sigterm_handler();
    install_sigwinch_handler();
    fflush(stdout);
    PlayOptions opts = {.tty_output = true};
    int rc = play(entry, cfg.effect_config, cfg.tc, LOGO, rng_seeded(1), &opts);
    fflush(stdout);
    entry->free_config(cfg.effect_config);
    free(cfg.effect_config);
    if (terminated()) {
        die_from_sigterm();
    }
    return rc == 0 && !interrupted();
}

// glyphfx --help, or `glyphfx <effect> --help` when an effect is named.
static int print_help(const CliConfig *cfg, bool effect_help) {
    int cols = 0;
    int rows = 0;
    CliStyle style = help_style(cfg, &cols, &rows);
    if (effect_help) {
        cli_print_effect_help(cfg->effect_entry, &style);
        return 0;
    }
    bool logo = style.color && cols >= LOGO_COLS + 1 && rows > LOGO_ROWS + 1;
    if (logo && !play_logo(cfg)) {
        return 1;
    }
    cli_print_help(&style, logo);
    return 0;
}

#if defined(_WIN32)
static void *g_vt_token;
static void restore_vt_on_exit(void) {
    win32_restore_vt(g_vt_token, stdout);
}
#endif

#ifdef _WIN32
static int run_cli(int argc, char **argv) {
#else
int main(int argc, char **argv) {
#endif
    restore_sigpipe();
#if defined(_WIN32)
    // Binary stdio so CRLF translation and Ctrl-Z never touch dumps or
    // frames. Effect output is ANSI already; enable VT when stdout is a
    // real console and restore the mode on the way out. die_from_sigterm
    // uses _Exit, which skips atexit, but that path only runs while the
    // console itself is being torn down.
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
    g_vt_token = win32_enable_vt(stdout);
    atexit(restore_vt_on_exit);
#endif

    CliConfig cfg;
    int rc = cli_parse(argc, argv, &cfg);
    if (rc != 0) {
        return rc;
    }
    if (cfg.version) {
        cli_print_version();
        return 0;
    }
    if (cfg.help) {
        return print_help(&cfg, false);
    }
    if (cfg.help_effect) {
        return print_help(&cfg, true);
    }
    if (cfg.print_completion) {
        cli_print_completion(cfg.print_completion);
        return 0;
    }
    // Run at a terminal with nothing to animate: say how to use it. A pipe,
    // even an empty one, keeps ttfx's "NO INPUT." below.
    if (!cfg.input_file && !cfg.m0_dump && !cfg.parity_dump && stream_is_console(stdin)) {
        bool effect_help = cfg.effect_entry && !cfg.random_effect;
        int help_rc = print_help(&cfg, effect_help);
        if (cfg.effect_entry && cfg.effect_config) {
            ((const EffectEntry *)cfg.effect_entry)->free_config(cfg.effect_config);
            free(cfg.effect_config);
        }
        return help_rc;
    }

    char *input = NULL;
    size_t input_len = 0;
    if (cfg.input_file) {
#ifdef _WIN32
        FILE *f = win32_open_input(cfg.input_file);
#else
        FILE *f = fopen(cfg.input_file, "rb");
#endif
        if (!f) {
            printf("Error reading input file: %s\n", strerror(errno));
            return 1;
        }
        input = read_all(f, &input_len);
        fclose(f);
        if (!input) {
            printf("Error reading input file: out of memory\n");
            return 1;
        }
    } else if (stream_is_console(stdin)) {
        input = calloc(1, 1);
        input_len = 0;
    } else {
        input = read_all(stdin, &input_len);
        if (!input) {
            printf("Error decoding input: out of memory\n");
            return 1;
        }
    }

    uint32_t *cps = NULL;
    size_t cp_count = 0;
    if (utf8_decode_strict(input, input_len, &cps, &cp_count, NULL) != 0) {
        printf("Error decoding input: invalid utf-8 sequence\n");
        free(input);
        return 1;
    }

    if (is_whitespace_only(cps, cp_count)) {
        printf("NO INPUT.\n");
        free(cps);
        free(input);
        return 1;
    }
    free(cps);

    if (cfg.m0_dump) {
        int m0 = run_m0_dump(input, &cfg);
        if (cfg.effect_entry) {
            ((const EffectEntry *)cfg.effect_entry)->free_config(cfg.effect_config);
            free(cfg.effect_config);
        }
        free(input);
        return m0;
    }

    if (!cfg.effect_entry && !cfg.random_effect) {
        fputs("Error: No effect specified.\n", stderr);
        free(input);
        return 1;
    }

    Rng rng = cfg.has_seed ? rng_seeded(cfg.seed) : rng_from_entropy();

    if (cfg.random_effect) {
        const EffectEntry *names[128];
        size_t name_count = 0;
        for (size_t i = 0; i < effect_entry_count(); i++) {
            const EffectEntry *entry = effect_entry_at(i);
            if (!entry) {
                continue;
            }
            // The originals join the draw only when named, so a seeded
            // --random-effect run picks exactly what ttfx picks.
            if (effect_is_original(entry) && !cfg.include_effects.provided) {
                continue;
            }
            if (cfg.include_effects.provided) {
                bool included = false;
                for (size_t k = 0; k < cfg.include_effects.len; k++) {
                    if (strcmp(cfg.include_effects.items[k], entry->name) == 0) {
                        included = true;
                        break;
                    }
                }
                if (!included) {
                    continue;
                }
            }
            bool excluded = false;
            for (size_t k = 0; k < cfg.exclude_effects.len; k++) {
                if (strcmp(cfg.exclude_effects.items[k], entry->name) == 0) {
                    excluded = true;
                    break;
                }
            }
            if (excluded) {
                continue;
            }
            if (name_count < 128) {
                names[name_count++] = entry;
            }
        }
        if (name_count == 0) {
            fputs("Error: No effects available after filtering.\n", stderr);
            free(input);
            return 1;
        }
        const EffectEntry *picked = names[rng_choice_index(&rng, name_count)];
        cfg.effect_entry = picked;
        if (cfg.effect_config) {
            picked->free_config(cfg.effect_config);
            free(cfg.effect_config);
        }
        cfg.effect_config = calloc(1, picked->config_size);
        if (!cfg.effect_config) {
            free(input);
            return 1;
        }
        picked->defaults(cfg.effect_config);
    }

    const EffectEntry *entry = (const EffectEntry *)cfg.effect_entry;

    bool tty_output = !cfg.parity_dump && stream_is_console(stdout) != 0;
    if (!cfg.parity_dump) {
        install_sigint_handler();
    }
    if (tty_output) {
        install_sigterm_handler();
        install_sigwinch_handler();
    }

    PlayOptions play_opts = {
        .tty_output = tty_output,
        .parity_dump = cfg.parity_dump,
        .virtual_clock = cfg.virtual_clock,
        .has_max_frames = cfg.has_max_frames,
        .max_frames = cfg.max_frames,
    };
    int exit_code = play(entry, cfg.effect_config, cfg.tc, input, rng, &play_opts);

    entry->free_config(cfg.effect_config);
    free(cfg.effect_config);
    free(input);
    if (terminated()) {
        die_from_sigterm();
    }
    if (interrupted() && exit_code == 0) {
        exit_code = 1;
    }
    return exit_code;
}
#ifdef _WIN32
// The narrow CRT startup has already lost characters outside the ANSI page.
int wmain(int argc, wchar_t **wide) {
    char **argv = calloc((size_t)argc + 1, sizeof(*argv));
    if (!argv) return 1;
    int i = 0;
    for (; i < argc; ++i) {
        argv[i] = win32_utf8(wide[i]);
        if (!argv[i]) break;
    }
    int rc = i == argc ? run_cli(argc, argv) : 1;
    while (i) free(argv[--i]);
    free(argv);
    return rc;
}
#endif
