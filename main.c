/*
 * main.c — Driver for maynix/mcc (native Maynix primary target + host Unix)
 */
#include "mcc.h"
#include "lex.h"
#include "ast.h"
#include "ir.h"

static void usage(void) {
    const char *msg =
        "Usage: mcc [options] -o <out.mo> <input.c>\n"
        "Options:\n"
        "  -c                  Compile to relocatable MOBJ v2 (.mo)\n"
        "  --mexe              Emit _mexe_entry & syscall divide trampolines\n"
        "  -O0, -O1, -O2       Optimization level (default: -O2)\n"
        "  -m32, -m64          Target MAYN32 or MAYN64 (default: -m64)\n"
        "  -mdiv=soft|syscall|portal  Divide lowering mode\n"
        "  -mdma               Enable DMA engine macros (__MAYN_DMA__)\n"
        "  -mfpu               Alias for -mfpu=portal (also defines __MAYN_FPU__)\n"
        "  -mfpu=auto|portal|soft|syscall  Float lowering mode (default: auto)\n"
        "  -mxalus             Enable XALUS support\n"
        "  -mrequire=<module>  Require specific hardware module\n"
        "  --enable-xalus      Explicitly enable XALUS\n"
        "  -I<dir>             Add include search path\n"
        "  -D<name>[=val]      Define preprocessor macro\n"
        "  -Wall, -Wextra      Enable diagnostic warning sets\n"
        "  -Werror[=<warn>]    Treat warnings (or specific warning) as errors\n"
        "  -W<warn>, -Wno-<w>  Enable/disable individual warning\n"
        "  -w                  Inhibit all warnings\n"
        "  -ferror-limit=<N>   Stop after N errors (default: 20)\n";
    mcc_write(STDERR_FILENO, msg, (int)strlen(msg));
    mcc_exit(1);
}

int main(int argc, char **argv) {
#ifdef __MAYN__
    char *mayn_av[32];
    if (argc == 0) {
        argc = u_argc();
        if (argc > 32) argc = 32;
        for (int i = 0; i < argc; i++) mayn_av[i] = u_argv(i);
        argv = mayn_av;
    }
#ifdef __MAYN32__
    mcc_target.arch = ARCH_MAYN32;
#else
    mcc_target.arch = ARCH_MAYN64;
#endif
    mcc_target.mexe_mode = 1;
    mcc_target.has_xalus = 0;
    mcc_target.n_required_modules = 0;
#else
    g_host_argc = argc;
    g_host_argv = argv;
#endif

    const char *in_path = NULL;
    const char *out_path = NULL;

    mcc_diag_init();

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "-O0") == 0) {
            mcc_target.opt_level = 0;
        } else if (strcmp(arg, "-O1") == 0) {
            mcc_target.opt_level = 1;
        } else if (strcmp(arg, "-O2") == 0) {
            mcc_target.opt_level = 2;
        } else if (strcmp(arg, "-m32") == 0) {
            mcc_target.arch = ARCH_MAYN32;
        } else if (strcmp(arg, "-m64") == 0) {
            mcc_target.arch = ARCH_MAYN64;
        } else if (strcmp(arg, "-c") == 0) {
            mcc_target.compile_only = 1;
        } else if (strcmp(arg, "--mexe") == 0) {
            mcc_target.mexe_mode = 1;
        } else if (strcmp(arg, "-mdiv=soft") == 0) {
            mcc_target.div_mode = DIV_SOFT;
            mcc_target.div_mode_explicit = 1;
        } else if (strcmp(arg, "-mdiv=syscall") == 0) {
            mcc_target.div_mode = DIV_SYSCALL;
            mcc_target.div_mode_explicit = 1;
        } else if (strcmp(arg, "-mdiv=portal") == 0) {
            mcc_target.div_mode = DIV_PORTAL;
            mcc_target.div_mode_explicit = 1;
        } else if (strcmp(arg, "-mno-mul") == 0) {
            mcc_target.has_hw_mul = 0;
        } else if (strcmp(arg, "-mno-div") == 0) {
            mcc_target.div_mode = DIV_SOFT;
            mcc_target.div_mode_explicit = 1;
        } else if (strcmp(arg, "-mdma") == 0) {
            mcc_target.has_dma = 1;
        } else if (strcmp(arg, "-mfpu") == 0 || strcmp(arg, "-mfpu=portal") == 0) {
            mcc_target.has_hw_fpu = 1;
            mcc_target.fpu_mode = FPU_PORTAL;
            mcc_target.fpu_mode_explicit = 1;
        } else if (strcmp(arg, "-mfpu=auto") == 0) {
            mcc_target.fpu_mode = FPU_AUTO;
            mcc_target.fpu_mode_explicit = 1;
        } else if (strcmp(arg, "-mfpu=soft") == 0 || strcmp(arg, "-mno-fpu") == 0) {
            mcc_target.has_hw_fpu = 0;
            mcc_target.fpu_mode = FPU_SOFT;
            mcc_target.fpu_mode_explicit = 1;
        } else if (strcmp(arg, "-mfpu=syscall") == 0) {
            mcc_target.fpu_mode = FPU_SYSCALL;
            mcc_target.fpu_mode_explicit = 1;
        } else if (strcmp(arg, "-o") == 0) {
            if (++i >= argc) usage();
            out_path = argv[i];
        } else if (strncmp(arg, "-I", 2) == 0) {
            const char *dir = arg[2] ? arg + 2 : (++i < argc ? argv[i] : NULL);
            if (!dir) usage();
            pp_add_include_path(dir);
        } else if (strncmp(arg, "-D", 2) == 0) {
            const char *def = arg[2] ? arg + 2 : (++i < argc ? argv[i] : NULL);
            if (!def) usage();
            int eq_idx = mcc_strchr_idx(def, '=');
            if (eq_idx >= 0) {
                char name[128];
                int n = eq_idx;
                if (n >= 128) n = 127;
                memcpy(name, def, (size_t)n);
                name[n] = '\0';
                pp_define(name, def + eq_idx + 1);
            } else {
                pp_define(def, "1");
            }
        } else if (mcc_diag_parse_flag(arg)) {
            /* handled by diagnostic config */
        } else if (strcmp(arg, "-mxalus") == 0) {
            mcc_target.has_xalus = 1;
        } else if (strncmp(arg, "-mrequire=", 10) == 0) {
            const char *module = arg + 10;
            if (mcc_target.n_required_modules < 32) {
                mcc_target.required_modules[mcc_target.n_required_modules++] = mcc_strdup(module);
            }
        } else if (strcmp(arg, "--enable-xalus") == 0) {
            mcc_target.has_xalus = 1;
        } else if (arg[0] == '-') {
            usage();
        } else {
            in_path = arg;
        }
    }

    if (!in_path) usage();

    /* Default divide lowering based on mode */
    if (!mcc_target.div_mode_explicit) {
        mcc_target.div_mode = mcc_target.mexe_mode ? DIV_SYSCALL : DIV_SOFT;
    }

    mcc_diag.main_file = in_path;
    char *pp_src = pp_preprocess_file(in_path);

    mcc_arena_t arena;
    arena_init(&arena);

    token_t *toks = lex_tokenize(&arena, pp_src, in_path);
    free(pp_src);

    prog_t *prog = parse_program(&arena, toks);
    sema_check(&arena, prog);
    mcc_diag_finish();

    ir_prog_t *ir = ir_lower_program(&arena, prog);
    ir_inline_program(&arena, ir);
    for (ir_func_t *fn = ir->funcs; fn; fn = fn->next) {
        ir_optimize_func(&arena, fn);
        slot_alloc_func(&arena, fn);
    }

#ifdef __MAYN__
    const char *final_out = mcc_target.compile_only ? (out_path ? out_path : "out.mo") : "/tmp/.mcc_out.mo";
#else
    const char *final_out = out_path ? out_path : "out.mo";
#endif
    int fd = mcc_open(final_out, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0) mcc_die(final_out, 0, "cannot open output file");
    codegen_mayn(ir, fd);
    mcc_close(fd);

    arena_free(&arena);
#ifdef __MAYN__
    if (!mcc_target.compile_only) {
        const char *exe_out = out_path ? out_path : "a.out";
        char *ld_av[23];
        ld_av[0] = "/bin/ld";
        ld_av[1] = "/tmp/.mcc_out.mo";
        ld_av[2] = "--library"; ld_av[3] = "/usr/lib/string.mo";
        ld_av[4] = "--library"; ld_av[5] = "/usr/lib/env.mo";
        ld_av[6] = "--library"; ld_av[7] = "/usr/lib/stdio.mo";
        ld_av[8] = "--library"; ld_av[9] = "/usr/lib/printf.mo";
        ld_av[10] = "--library"; ld_av[11] = "/usr/lib/format.mo";
        ld_av[12] = "--library"; ld_av[13] = "/usr/lib/file.mo";
        ld_av[14] = "--library"; ld_av[15] = "/usr/lib/stdlib.mo";
        ld_av[16] = "--library"; ld_av[17] = "/usr/lib/heap.mo";
        ld_av[18] = "--library"; ld_av[19] = "/usr/lib/net.mo";
        ld_av[20] = "-o";
        ld_av[21] = (char *)exe_out;
        ld_av[22] = (char *)0;
        int pid = spawn("/bin/ld", ld_av, SPAWN_FG);
        int rc = 1;
        if (pid > 0) {
            int st = 0;
            if (waitpid(pid, &st, 0) > 0) rc = (st >> 8) & 0xFF;
        }
        unlink("/tmp/.mcc_out.mo");
        return rc;
    }
#endif
    return 0;
}
