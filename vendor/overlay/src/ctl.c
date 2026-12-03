/* Command-line client for the control socket.
 *
 *   ctl list
 *   ctl add node='{"type":"pattern","target":"bars"}'
 *   ctl set id=2 props='{"opacity":0.5}'
 *   ctl '{"op":"reorder","order":[3,1,2]}'
 *   ctl -f subscribe              # keep printing change events
 *   echo '{"op":"list"}' | ctl    # one request per stdin line
 *
 * Short form: the first word is "op", each key=value adds a member; values
 * that parse as JSON (numbers, true/false/null, objects, arrays, quoted
 * strings) are sent as such, anything else as a string.
 *
 *   ctl -l                        # every command and its parameters
 *   ctl -n set id=2 props='{"opacity":0.5}'   # print the request, send nothing
 *
 * The command list below mirrors SPEC.md; tests/api.py fails if they
 * diverge. ctl itself forwards any op: the backend is the authority. */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static const char *commands[][2] = {
    { "ping",      "" },
    { "list",      "" },
    { "get",       "id=N" },
    { "add",       "node={...}" },
    { "remove",    "id=N" },
    { "enable",    "id=N" },
    { "disable",   "id=N" },
    { "set",       "id=N props={...}" },
    { "reorder",   "order=[id,...]" },
    { "move",      "id=N z=N" },
    { "clear",     "" },
    { "save",      "[path=FILE]" },
    { "load",      "path=FILE | profile={...}" },
    { "windows",   "" },
    { "types",     "" },
    { "targets",   "type=TYPE" },
    { "status",    "" },
    { "subscribe", "" },
};

static void list_commands(void)
{
    for (size_t i = 0; i < sizeof commands / sizeof *commands; i++)
        printf("%-10s %s\n", commands[i][0], commands[i][1]);
}

static int connect_to(const char *path)
{
    struct sockaddr_un sa;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) { close(fd); return -1; }
    return fd;
}

static int looks_like_json(const char *v)
{
    char *end;
    if (!*v) return 0;
    if (*v == '{' || *v == '[' || *v == '"') return 1;
    if (!strcmp(v, "true") || !strcmp(v, "false") || !strcmp(v, "null")) return 1;
    strtod(v, &end);
    return !*end && (isdigit((unsigned char)*v) || *v == '-');
}

static void append(char **buf, size_t *len, size_t *cap, const char *s)
{
    size_t n = strlen(s);
    if (*len + n + 1 > *cap) {
        while (*len + n + 1 > *cap) *cap = *cap ? *cap * 2 : 256;
        *buf = realloc(*buf, *cap);
        if (!*buf) exit(1);
    }
    memcpy(*buf + *len, s, n + 1);
    *len += n;
}

static void append_str(char **buf, size_t *len, size_t *cap, const char *s)
{
    char e[8];
    append(buf, len, cap, "\"");
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') { e[0] = '\\'; e[1] = *s; e[2] = 0; append(buf, len, cap, e); }
        else if ((unsigned char)*s < 0x20) { snprintf(e, sizeof e, "\\u%04x", *s); append(buf, len, cap, e); }
        else { e[0] = *s; e[1] = 0; append(buf, len, cap, e); }
    }
    append(buf, len, cap, "\"");
}

/* The protocol is one request per line. A raw newline can only be
 * whitespace between JSON tokens (inside strings it must be escaped), so
 * turning it into a space keeps the request intact. */
static void flatten(char *s)
{
    for (; *s; s++)
        if (*s == '\n' || *s == '\r') *s = ' ';
}

static char *build_request(int argc, char **argv)
{
    char *buf = NULL;
    size_t len = 0, cap = 0;
    if (argv[0][0] == '{') {
        flatten(argv[0]);
        append(&buf, &len, &cap, argv[0]);
        return buf;
    }
    append(&buf, &len, &cap, "{\"op\":");
    append_str(&buf, &len, &cap, argv[0]);
    for (int i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (!eq) { fprintf(stderr, "ctl: expected key=value, got %s\n", argv[i]); exit(2); }
        *eq = 0;
        append(&buf, &len, &cap, ",");
        append_str(&buf, &len, &cap, argv[i]);
        append(&buf, &len, &cap, ":");
        if (looks_like_json(eq + 1)) { flatten(eq + 1); append(&buf, &len, &cap, eq + 1); }
        else append_str(&buf, &len, &cap, eq + 1);
    }
    append(&buf, &len, &cap, "}");
    return buf;
}

/* Print one reply line; returns 1 if it said ok. */
static int read_reply(FILE *in, int print)
{
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, in)) > 0) {
        if (!strncmp(line, "{\"event\"", 8)) { /* async event, not our reply */
            if (print) fputs(line, stdout);
            continue;
        }
        if (print) fputs(line, stdout);
        int ok = strstr(line, "\"ok\":true") != NULL;
        free(line);
        return ok;
    }
    free(line);
    fprintf(stderr, "ctl: connection closed\n");
    return -1;
}

int main(int argc, char **argv)
{
    const char *path = getenv("VOUT_SOCKET");
    char def[512];
    int follow = 0, quiet = 0, dry = 0, opt;
    if (!path) {
        const char *rt = getenv("XDG_RUNTIME_DIR");
        if (rt && *rt) snprintf(def, sizeof def, "%s/vout.sock", rt);
        else snprintf(def, sizeof def, "/tmp/vout-%u.sock", (unsigned)getuid());
        path = def;
    }
    while ((opt = getopt(argc, argv, "+s:fqlnh")) != -1) {
        switch (opt) {
        case 'l': list_commands(); return 0;
        case 'n': dry = 1; break;
        case 's': path = optarg; break;
        case 'f': follow = 1; break;
        case 'q': quiet = 1; break;
        default:
            fprintf(stderr, "usage: %s [-s socket] [-f] [-q] [op [key=value...] | json]\n       %s -l   (list commands)   -n  (print the request only)\n", argv[0], argv[0]);
            return opt == 'h' ? 0 : 2;
        }
    }
    if (dry) {
        if (optind >= argc) { fprintf(stderr, "ctl: -n needs a command\n"); return 2; }
        char *req = build_request(argc - optind, argv + optind);
        printf("%s\n", req);
        free(req);
        return 0;
    }
    int fd = connect_to(path);
    if (fd < 0) {
        fprintf(stderr, "ctl: cannot connect to %s: %s\n", path, strerror(errno));
        return 1;
    }
    FILE *in = fdopen(fd, "r");
    int status = 0;

    if (optind < argc) {
        char *req = build_request(argc - optind, argv + optind);
        dprintf(fd, "%s\n", req);
        free(req);
        int ok = read_reply(in, !quiet);
        status = ok == 1 ? 0 : 1;
    } else {
        char *line = NULL;
        size_t cap = 0;
        while (getline(&line, &cap, stdin) > 0) {
            if (line[0] == '\n') continue;
            dprintf(fd, "%s%s", line, strchr(line, '\n') ? "" : "\n");
            if (read_reply(in, !quiet) != 1) status = 1;
        }
        free(line);
    }
    if (follow) {
        char *line = NULL;
        size_t cap = 0;
        while (getline(&line, &cap, in) > 0) { fputs(line, stdout); fflush(stdout); }
        free(line);
    }
    fclose(in);
    return status;
}
