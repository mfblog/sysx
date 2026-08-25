// sysx — run commands as systemd services.
// Generates a unit file for the given command in /etc/systemd/system/, then
// reloads the daemon, enables and starts the service via systemctl.

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef VERSION
#define VERSION "Unknown"
#endif

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

/* Log with a timestamp prefix to stderr, then exit with status 1. */
[[noreturn, gnu::format(printf, 1, 2)]] static void log_fatalf(const char *fmt, ...)
{
    const time_t now = time(nullptr);
    struct tm tmv;
    localtime_r(&now, &tmv);
    fprintf(stderr, "%04d/%02d/%02d %02d:%02d:%02d ", tmv.tm_year + 1900,
            tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

[[noreturn]] static void oom(void) { log_fatalf("out of memory"); }

/* Growable byte buffer. */
typedef struct {
    char *data;
    size_t len, cap;
} Buf;

static void buf_reserve(Buf *b, size_t extra)
{
    if (b->len + extra > b->cap) {
        size_t ncap = b->cap == 0 ? 256 : b->cap;
        while (ncap < b->len + extra)
            ncap *= 2;
        b->data = realloc(b->data, ncap);
        if (b->data == nullptr)
            oom();
        b->cap = ncap;
    }
}

static void buf_append_n(Buf *b, const char *s, size_t n)
{
    buf_reserve(b, n + 1); /* room for the NUL terminator */
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void buf_append(Buf *b, const char *s) { buf_append_n(b, s, strlen(s)); }

/* Command-line flags: single flags, `-x` and `--x` alike, `-x=v` or
   `-x v`, and bool flags never consume the next argument. */
typedef enum { FLAG_BOOL, FLAG_STRING, FLAG_LIST } FlagKind;

typedef struct {
    const char *name;
    FlagKind kind;
    const char *help;
    const char *def; /* usage suffix, e.g. ` (default "simple")` */
    bool set;
    bool bval;
    char *sval;  /* owned; nullptr until set */
    char **list; /* owned items */
    size_t nlist, clist;
} Flag;

/* In alphabetical order. */
static Flag flags[] = {
    {.name = "E", .kind = FLAG_LIST,
     .help = "Environment files to load (can specify multiple)"},
    {.name = "dry", .kind = FLAG_BOOL, .help = "Print service file without creating it"},
    {.name = "e", .kind = FLAG_LIST,
     .help = "Set environment variables (can specify multiple)"},
    {.name = "g", .kind = FLAG_STRING, .help = "Group to run the service as"},
    {.name = "n", .kind = FLAG_STRING, .help = "Specify service name"},
    {.name = "t", .kind = FLAG_STRING, .help = "Service type (simple, forking, etc.)",
     .def = " (default \"simple\")"},
    {.name = "u", .kind = FLAG_STRING, .help = "User to run the service as"},
    {.name = "v", .kind = FLAG_BOOL, .help = "Print version"},
    {.name = "w", .kind = FLAG_STRING, .help = "Working directory"},
};

static Flag *find_flag(const char *name, size_t nlen)
{
    for (size_t i = 0; i < ARRAY_LEN(flags); i++)
        if (strlen(flags[i].name) == nlen && memcmp(flags[i].name, name, nlen) == 0)
            return &flags[i];
    return nullptr;
}

static Flag *get_flag(const char *name) { return find_flag(name, strlen(name)); }

/* Accepted boolean spellings. Returns 1/0, or -1 for invalid input. */
static int parse_bool(const char *s)
{
    static const char *const yes[] = {"1", "t", "T", "true", "TRUE", "True"};
    static const char *const no[] = {"0", "f", "F", "false", "FALSE", "False"};
    for (size_t i = 0; i < ARRAY_LEN(yes); i++)
        if (strcmp(s, yes[i]) == 0)
            return 1;
    for (size_t i = 0; i < ARRAY_LEN(no); i++)
        if (strcmp(s, no[i]) == 0)
            return 0;
    return -1;
}

static void list_append(Flag *f, const char *value)
{
    if (f->nlist == f->clist) {
        f->clist = f->clist == 0 ? 4 : f->clist * 2;
        f->list = realloc(f->list, f->clist * sizeof(*f->list));
        if (f->list == nullptr)
            oom();
    }
    f->list[f->nlist] = strdup(value);
    if (f->list[f->nlist] == nullptr)
        oom();
    f->nlist++;
}

static void usage(const char *prog)
{
    fprintf(stderr, "Create systemd service with enhanced configuration\n");
    fprintf(stderr, "Usage: %s [options] <command> [args...]\n", prog);
    for (size_t i = 0; i < ARRAY_LEN(flags); i++) {
        const Flag *f = &flags[i];
        char line[64];
        size_t n = (size_t)snprintf(line, sizeof(line), "  -%s", f->name);
        if (f->kind == FLAG_STRING)
            n += (size_t)snprintf(line + n, sizeof(line) - n, " string");
        else if (f->kind == FLAG_LIST)
            n += (size_t)snprintf(line + n, sizeof(line) - n, " value");
        /* Keep usage on the same line when the flag column is <= 4. */
        if (n <= 4)
            fprintf(stderr, "%s\t%s", line, f->help);
        else
            fprintf(stderr, "%s\n    \t%s", line, f->help);
        if (f->def != nullptr)
            fprintf(stderr, "%s", f->def);
        fputc('\n', stderr);
    }
    printf("\nExample:\n");
    printf("  sysx -t simple -u nobody -g nogroup -e \"ENV=prod\" -E /etc/myenv /path/to/app --arg\n");
}

/* Parse flags until the first positional argument. Returns -1 on success,
   0 for -h/-help (usage, exit 0), or 2 for a flag error (usage, exit 2). */
static int parse_flags(int argc, char **argv, int *first_pos)
{
    int i = 1;
    for (; i < argc; i++) {
        const char *arg = argv[i];
        if (arg[0] != '-' || arg[1] == '\0')
            break; /* positional (a bare "-" is not a flag) */
        const char *name = arg + 1;
        if (name[0] == '-') {
            name++;
            if (name[0] == '\0') { /* "--" terminates flag parsing */
                i++;
                break;
            }
        }
        if (name[0] == '-' || name[0] == '=') {
            fprintf(stderr, "bad flag syntax: %s\n", arg);
            usage(argv[0]);
            return 2;
        }
        const char *eq = strchr(name, '=');
        const size_t nlen = eq == nullptr ? strlen(name) : (size_t)(eq - name);
        Flag *f = find_flag(name, nlen);
        if (f == nullptr) {
            if ((nlen == 1 && name[0] == 'h') ||
                (nlen == 4 && memcmp(name, "help", 4) == 0)) {
                usage(argv[0]);
                return 0;
            }
            fprintf(stderr, "flag provided but not defined: -%.*s\n", (int)nlen, name);
            usage(argv[0]);
            return 2;
        }
        const char *value = eq == nullptr ? nullptr : eq + 1;
        if (f->kind == FLAG_BOOL) {
            if (eq != nullptr) {
                const int b = parse_bool(value);
                if (b < 0) {
                    fprintf(stderr, "invalid boolean value \"%s\" for -%s: parse error\n",
                            value, f->name);
                    usage(argv[0]);
                    return 2;
                }
                f->bval = b != 0;
            } else {
                f->bval = true;
            }
            f->set = true;
        } else {
            if (eq == nullptr) {
                if (i + 1 >= argc) {
                    fprintf(stderr, "flag needs an argument: -%s\n", f->name);
                    usage(argv[0]);
                    return 2;
                }
                value = argv[++i];
            }
            if (f->kind == FLAG_STRING) {
                free(f->sval);
                f->sval = strdup(value);
                if (f->sval == nullptr)
                    oom();
            } else {
                list_append(f, value);
            }
            f->set = true;
        }
    }
    *first_pos = i;
    return -1;
}

/* Strip trailing slashes, return the part after the last '/'. An all-slashes
   input yields "/". Mutates p; returns a pointer into it. */
static char *path_base(char *p)
{
    const size_t len = strlen(p);
    if (len > 0 && strspn(p, "/") == len)
        return p; /* all slashes: Base yields "/" */
    size_t n = len;
    while (n > 0 && p[n - 1] == '/')
        p[--n] = '\0';
    char *slash = strrchr(p, '/');
    return slash == nullptr ? p : slash + 1;
}

/* Replace " ", "/", "\\", "." with "-". */
static void sanitize_name(char *name)
{
    for (char *p = name; *p != '\0'; p++)
        if (*p == ' ' || *p == '/' || *p == '\\' || *p == '.')
            *p = '-';
}

/* Lexically clean an absolute path in place: collapse repeated slashes, drop
   "." components, resolve "..". A trailing slash is preserved (except at the
   root). */
static void clean_abs_path(char *p)
{
    char *out = p;
    const char *in = p;
    const size_t n = strlen(p);
    const bool trailing = n > 1 && p[n - 1] == '/';
    *out++ = '/';
    while (*in == '/')
        in++;
    for (;;) {
        const char *start = in;
        while (*in != '\0' && *in != '/')
            in++;
        const size_t len = (size_t)(in - start);
        if (len == 0)
            break;
        if (len == 1 && start[0] == '.') {
            if (*in == '\0')
                break;
            while (*in == '/')
                in++;
            continue;
        }
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            /* pop the previous component, stopping at its leading '/' */
            if (out > p + 1) {
                out--;
                while (out > p && out[0] != '/')
                    out--;
            }
            if (*in == '\0')
                break;
            while (*in == '/')
                in++;
            continue;
        }
        if (out != p + 1)
            *out++ = '/';
        memmove(out, start, len);
        out += len;
        if (*in == '\0')
            break;
        while (*in == '/')
            in++;
    }
    if (trailing && out > p + 1)
        *out++ = '/';
    *out = '\0';
}

typedef struct {
    const char *description;
    const char *type;
    const char *user;
    const char *group;
    const char *exec_start;
    const char *working_directory;
    char *const *environments;
    size_t n_environments;
    char *const *env_files;
    size_t n_env_files;
} ServiceConfig;

/* Render the unit file. Optional lines appear only when set; exactly one
   blank line separates the [Service] section from [Install]. */
static void render_service(const ServiceConfig *c, Buf *out)
{
    buf_append(out, "[Unit]\nDescription=");
    buf_append(out, c->description);
    buf_append(out, "\nAfter=network.target\n\n[Service]\nExecStart=");
    buf_append(out, c->exec_start);
    buf_append(out, "\nWorkingDirectory=");
    buf_append(out, c->working_directory);
    buf_append(out, "\nRestart=always\nRestartSec=5\nType=");
    buf_append(out, c->type);
    if (c->user[0] != '\0') {
        buf_append(out, "\nUser=");
        buf_append(out, c->user);
    }
    if (c->group[0] != '\0') {
        buf_append(out, "\nGroup=");
        buf_append(out, c->group);
    }
    for (size_t i = 0; i < c->n_environments; i++) {
        buf_append(out, "\nEnvironment=");
        buf_append(out, c->environments[i]);
    }
    for (size_t i = 0; i < c->n_env_files; i++) {
        buf_append(out, "\nEnvironmentFile=");
        buf_append(out, c->env_files[i]);
    }
    buf_append(out, "\n\n[Install]\nWantedBy=multi-user.target\n");
}

/* Run `systemctl <action> [unit]` with inherited stdio. On failure, report
   the error and exit with status 1. */
static void run_systemctl(const char *action, const char *unit, const char *what)
{
    int pfd[2];
    if (pipe(pfd) != 0)
        log_fatalf("Error %s: fork/exec systemctl: %s", what, strerror(errno));
    (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    const pid_t pid = fork();
    if (pid < 0) {
        const int e = errno;
        close(pfd[0]);
        close(pfd[1]);
        log_fatalf("Error %s: fork/exec systemctl: %s", what, strerror(e));
    }
    if (pid == 0) {
        close(pfd[0]);
        char *const argv[] = {strdup("systemctl"), strdup(action),
                              unit == nullptr ? nullptr : strdup(unit), nullptr};
        if (argv[0] == nullptr || argv[1] == nullptr ||
            (unit != nullptr && argv[2] == nullptr))
            _exit(127);
        execvp("systemctl", argv);
        const int e = errno;
        const ssize_t wrc = write(pfd[1], &e, sizeof(e));
        (void)wrc;
        _exit(127);
    }
    close(pfd[1]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    int exec_errno = 0;
    const ssize_t got = read(pfd[0], &exec_errno, sizeof(exec_errno));
    close(pfd[0]);
    if (got > 0) {
        if (exec_errno == ENOENT)
            log_fatalf("Error %s: exec: \"systemctl\": executable file not found in $PATH",
                       what);
        log_fatalf("Error %s: exec: \"systemctl\": %s", what, strerror(exec_errno));
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) != 0)
        log_fatalf("Error %s: exit status %d", what, WEXITSTATUS(status));
    if (WIFSIGNALED(status))
        log_fatalf("Error %s: signal: %s", what, strsignal(WTERMSIG(status)));
}

int main(int argc, char **argv)
{
    Buf exec_start = {0};
    Buf rendered = {0};
    Buf path = {0};
    Buf unit = {0};
    FILE *fp = nullptr;

    int first = 1;
    const int pr = parse_flags(argc, argv, &first);
    if (pr >= 0)
        return pr;

    if (get_flag("v")->bval) {
        printf("Version: %s\n", VERSION);
        return 0;
    }

    char **cmd = argv + first;
    const int ncmd = argc - first;
    if (ncmd == 0) {
        usage(argv[0]);
        return 0;
    }

    /* Service name: -n, else the command's basename, then sanitized. */
    const Flag *nflag = get_flag("n");
    char *name;
    if (nflag->set && nflag->sval[0] != '\0') {
        name = strdup(nflag->sval);
    } else {
        name = strdup(cmd[0]);
        if (strchr(name, '/') != nullptr) {
            char *base = path_base(name);
            if (base != name)
                memmove(name, base, strlen(base) + 1);
        }
    }
    if (name == nullptr)
        oom();
    sanitize_name(name);

    /* ExecStart is absolutized against the process cwd, independent of -w;
       -w only sets WorkingDirectory=. */
    char *cwd = getcwd(nullptr, 0);
    if (cwd == nullptr)
        log_fatalf("Error getting working directory: getcwd: %s", strerror(errno));

    const Flag *wflag = get_flag("w");
    char *wd = strdup(wflag->set && wflag->sval[0] != '\0' ? wflag->sval : cwd);
    if (wd == nullptr)
        oom();

    const char *cmd0 = cmd[0];
    char *abs0;
    if (cmd0[0] == '/') {
        abs0 = strdup(cmd0);
    } else {
        /* Only insert "/" between non-empty elements. */
        const size_t wlen = strlen(cwd);
        const size_t clen = strlen(cmd0);
        const size_t extra = clen == 0 ? 0 : 1 + clen;
        abs0 = malloc(wlen + extra + 1);
        if (abs0 == nullptr)
            oom();
        memcpy(abs0, cwd, wlen);
        if (clen > 0) {
            abs0[wlen] = '/';
            memcpy(abs0 + wlen + 1, cmd0, clen + 1);
        } else {
            abs0[wlen] = '\0';
        }
    }
    clean_abs_path(abs0);

    buf_append(&exec_start, abs0);
    for (int i = 1; i < ncmd; i++) {
        buf_append(&exec_start, " ");
        buf_append(&exec_start, cmd[i]);
    }

    const Flag *tflag = get_flag("t");
    const Flag *uflag = get_flag("u");
    const Flag *gflag = get_flag("g");
    const Flag *eflag = get_flag("e");
    const Flag *Eflag = get_flag("E");

    ServiceConfig cfg = {
        .description = name,
        .type = tflag->set ? tflag->sval : "simple",
        .user = uflag->set ? uflag->sval : "",
        .group = gflag->set ? gflag->sval : "",
        .exec_start = exec_start.data,
        .working_directory = wd,
        .environments = eflag->list,
        .n_environments = eflag->nlist,
        .env_files = Eflag->list,
        .n_env_files = Eflag->nlist,
    };

    render_service(&cfg, &rendered);

    if (get_flag("dry")->bval) {
        printf("%s\n", rendered.data); /* adds a trailing newline */
        goto cleanup;
    }

    buf_append(&path, "/etc/systemd/system/");
    buf_append(&path, name);
    buf_append(&path, ".service");

    fp = fopen(path.data, "w");
    if (fp == nullptr)
        log_fatalf("Error creating service: failed to create service file: open %s: %s",
                   path.data, strerror(errno));
    if (fwrite(rendered.data, 1, rendered.len, fp) != rendered.len)
        log_fatalf("Error creating service: failed to write service file: write %s: %s",
                   path.data, strerror(errno));
    fclose(fp);

    buf_append(&unit, name);
    buf_append(&unit, ".service");

    run_systemctl("daemon-reload", nullptr, "reloading daemon");
    run_systemctl("enable", unit.data, "enabling service");
    run_systemctl("start", unit.data, "starting service");

    printf("Service %s successfully created!", name);

cleanup:
    for (size_t i = 0; i < ARRAY_LEN(flags); i++) {
        free(flags[i].sval);
        for (size_t j = 0; j < flags[i].nlist; j++)
            free(flags[i].list[j]);
        free(flags[i].list);
    }
    free(cwd);
    free(name);
    free(wd);
    free(abs0);
    free(exec_start.data);
    free(rendered.data);
    free(path.data);
    free(unit.data);
    return 0;
}
