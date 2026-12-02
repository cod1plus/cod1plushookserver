/*
 * lan_match.c - LAN mode: a local server binds itself to a FPSChallenge match from the game.
 *
 * On FPSChallenge's own servers the orchestrator starts cod_lnxded with "+match create <id>"
 * and cod1plus.c fetches the match (teams, roster, api_url) before the first frame. At a LAN
 * the servers are local and run all day, match after match: the players bind the running
 * server to their match themselves.
 *
 *   LAN mode = the server cvar lan_mode (created at 0 by this module, so `rcon lan_mode 1`
 *   works as typed; `set lan_mode 1` in the server config turns it on from the start).
 *
 *   In the game, ANYBODY while lan_mode is 1 (say or say_team; ignored otherwise):
 *       !match <id>    fetch match <id> from FPSChallenge, bind this server to it: teams,
 *                      roster, results posted to that match
 *       !match         which match is bound
 *       !endmatch      unbind (matchdata.cfg kept as matchdata.cfg.<id>.done)
 *   By rcon:   rcon set cod1x_match <id> | end    (works whatever lan_mode is)
 *
 *   ./lan.cfg (optional, re-read when it changes): lan_api_base "http://..." = another
 *   FPSChallenge API (tests); default COD1PLUS_API_BASE, else fpschallenge.eu.
 *
 * The chat is read where the PAM's events already are, in games_mp.log (say;<guid>;<slot>;
 * <name>;\x15<text>), by the log tailer thread - which also does the HTTP fetch, so the game
 * never waits. Replies are queued and sent on the game thread as the console's own "say" does
 * (SV_ConSay 0x8088368: SV_SendServerCommand(NULL, 0, "h \"\x15%s\"", text)). A binding
 * survives a restart: matchdata.cfg stays on disk and is loaded at startup as before.
 *
 * Addresses: cod_lnxded md5 d3ac406b, game.mp.i386.so md5 343f99cd.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <stdint.h>
#include <pthread.h>
#include <sys/stat.h>

#include "lan_match.h"

#define TAG "[lan]"
#define LAN_CFG_PATH "./lan.cfg"

#define VA_SV_SEND_SERVER_COMMAND 0x080920de   /* (client_t *cl or NULL = all, int, fmt, ...) */
#define RVA_CVAR_STRING           0x067b78     /* trap_Cvar_VariableStringBuffer(name, buf, size) */
#define RVA_TRAP_CVAR_SET         0x067ad7     /* trap_Cvar_Set(name, value) */
#define RVA_LEVEL                 0x18f220
#define L_TIME                    0x1e8

typedef void (*sv_send_server_command_t)(void *cl, int type, const char *fmt, ...);
typedef void (*cvar_string_t)(const char *name, char *buf, int size);
typedef void (*cvar_set_t)(const char *name, const char *value);

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static time_t       g_cfg_mtime = -1;
static char         g_api_base[256];
static volatile int g_lan_on;           /* the lan_mode cvar (game thread writes, tailer reads) */

/* replies: tailer -> game thread */
#define MSGQ 8
static char g_msgq[MSGQ][224];
static int  g_msg_head, g_msg_tail;

/* rcon requests: game thread -> tailer */
static char g_req_match[64];
static int  g_req_pending;

/* game thread */
static uintptr_t g_base;
static int       g_next_ms;
static int       g_lan_seen = -1;       /* lan_mode as last read, -1 = never */
static char      g_last_match_cvar[64] = "\x01";

const char *lan_match_api_base(void) { return g_api_base; }

static void reply(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void reply(const char *fmt, ...)
{
    char text[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    printf("%s %s\n", TAG, text);
    fflush(stdout);
    pthread_mutex_lock(&g_lock);
    if ((g_msg_tail + 1) % MSGQ != g_msg_head) {
        snprintf(g_msgq[g_msg_tail], sizeof(g_msgq[0]), "^3[LAN]^7 %s", text);
        g_msg_tail = (g_msg_tail + 1) % MSGQ;
    }
    pthread_mutex_unlock(&g_lock);
}

/* ------------------------------------------------------------------ lan.cfg (optional) */
static void trim(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\r' || s[n - 1] == '\n' || s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '"'))
        s[--n] = 0;
    size_t i = 0;
    while (s[i] == ' ' || s[i] == '\t' || s[i] == '"') i++;
    if (i) memmove(s, s + i, strlen(s + i) + 1);
}

static void load_config(void)
{
    struct stat st;
    if (stat(LAN_CFG_PATH, &st) != 0) {
        if (g_cfg_mtime != 0) { g_cfg_mtime = 0; g_api_base[0] = 0; }
        return;
    }
    if (st.st_mtime == g_cfg_mtime) return;
    g_cfg_mtime = st.st_mtime;
    FILE *f = fopen(LAN_CFG_PATH, "r");
    if (!f) return;
    char api[256] = "", line[1200];
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || (p[0] == '/' && p[1] == '/') || !*p) continue;
        char *sp = p + strcspn(p, " \t");
        if (!*sp) continue;
        *sp++ = 0;
        trim(sp);
        if (!strcasecmp(p, "lan_api_base")) snprintf(api, sizeof(api), "%s", sp);
    }
    fclose(f);
    snprintf(g_api_base, sizeof(g_api_base), "%s", api);
    printf("%s lan.cfg: API %s\n", TAG, api[0] ? api : "(default)");
    fflush(stdout);
}

/* ------------------------------------------------------------------ commands */
static int valid_id(const char *id)
{
    if (!*id || strlen(id) > 20) return 0;
    for (const char *p = id; *p; p++)
        if (!isalnum((unsigned char)*p) && *p != '-' && *p != '_') return 0;
    return 1;
}

static void do_bind(const char *id)
{
    char msg[200];
    if (!valid_id(id)) { reply("match id \"%.24s\" is not valid", id); return; }
    reply("match %s: asking FPSChallenge...", id);
    cod1plus_bind_match(id, msg, sizeof(msg));
    reply("%s", msg);
}

static void do_unbind(void)
{
    char msg[200];
    cod1plus_unbind_match(msg, sizeof(msg));
    reply("%s", msg);
}

static void command(const char *name, const char *text)
{
    char cmd[32] = "", arg[64] = "";
    if (!g_lan_on || text[0] != '!') return;                 /* not a LAN server: not ours */
    sscanf(text + 1, "%31s %63s", cmd, arg);
    if (!strcasecmp(cmd, "endmatch")) {
        printf("%s !endmatch from %s\n", TAG, name);
        do_unbind();
    } else if (!strcasecmp(cmd, "match")) {
        if (!arg[0]) {
            char msg[200];
            cod1plus_match_status(msg, sizeof(msg));
            reply("%s", msg);
        } else {
            printf("%s !match %s from %s\n", TAG, arg, name);
            do_bind(arg);
        }
    }
}

/* "  12:34 say;<guid>;<slot>;<name>;\x15<text>" (also say_team / sayteam) */
void lan_match_log_line(const char *line)
{
    if (!g_lan_on) return;
    const char *p = line;
    while (*p == ' ') p++;
    while (isdigit((unsigned char)*p) || *p == ':') p++;
    while (*p == ' ') p++;
    if (strncmp(p, "say;", 4) && strncmp(p, "sayteam;", 8) && strncmp(p, "say_team;", 9)) return;
    p = strchr(p, ';') + 1;                        /* guid */
    p = strchr(p, ';');                            /* slot */
    if (!p) return;
    p = strchr(p + 1, ';');                        /* name;text */
    if (!p) return;
    p++;
    const char *mark = strstr(p, ";\x15");         /* the chat marker ends the name */
    const char *sep = mark ? mark : strchr(p, ';');
    if (!sep) return;
    char name[64], text[160];
    size_t nl = (size_t)(sep - p);
    if (nl >= sizeof(name)) nl = sizeof(name) - 1;
    memcpy(name, p, nl);
    name[nl] = 0;
    const char *t = sep + 1;
    size_t o = 0;
    for (; *t && *t != '\r' && *t != '\n' && o + 1 < sizeof(text); t++)
        if ((unsigned char)*t >= 0x20) text[o++] = *t;  /* the \x15 marker out */
    text[o] = 0;
    if (text[0] == '!') command(name, text);
}

void lan_match_poll(void)
{
    char req[64];
    int pending;
    load_config();
    pthread_mutex_lock(&g_lock);
    pending = g_req_pending;
    snprintf(req, sizeof(req), "%s", g_req_match);
    g_req_pending = 0;
    pthread_mutex_unlock(&g_lock);
    if (!pending) return;
    if (!strcasecmp(req, "end") || !strcmp(req, "0")) do_unbind();
    else do_bind(req);
}

/* ------------------------------------------------------------------ game thread */
void lan_match_game_init(uintptr_t game_base)
{
    char v[16] = "";
    g_base = game_base;
    g_next_ms = 0;
    /* lan_mode must EXIST for `rcon lan_mode 1` (a cvar name as a command) to work */
    ((cvar_string_t)(g_base + RVA_CVAR_STRING))("lan_mode", v, sizeof(v));
    if (!v[0]) ((cvar_set_t)(g_base + RVA_TRAP_CVAR_SET))("lan_mode", "0");
}

void lan_match_frame(void)
{
    if (!g_base) return;
    /* replies, two a frame at most */
    for (int i = 0; i < 2; i++) {
        char text[224];
        pthread_mutex_lock(&g_lock);
        if (g_msg_head == g_msg_tail) { pthread_mutex_unlock(&g_lock); break; }
        snprintf(text, sizeof(text), "%s", g_msgq[g_msg_head]);
        g_msg_head = (g_msg_head + 1) % MSGQ;
        pthread_mutex_unlock(&g_lock);
        ((sv_send_server_command_t)VA_SV_SEND_SERVER_COMMAND)(NULL, 0, "h \"\x15%s\"", text);
    }
    /* lan_mode and rcon cod1x_match, once a second */
    const int now = *(const int *)(g_base + RVA_LEVEL + L_TIME);
    if (now < g_next_ms && g_next_ms - now < 5000) return;
    g_next_ms = now + 1000;
    char lan[16] = "", match[64] = "";
    ((cvar_string_t)(g_base + RVA_CVAR_STRING))("lan_mode", lan, sizeof(lan));
    ((cvar_string_t)(g_base + RVA_CVAR_STRING))("cod1x_match", match, sizeof(match));
    const int on = atoi(lan) != 0;
    if (on != g_lan_seen) {
        g_lan_on = on;
        if (g_lan_seen >= 0 || on)
            reply(on ? "LAN mode ON - type !match <id> to bind this server to your FPSChallenge match"
                     : "LAN mode OFF");
        g_lan_seen = on;
    }
    if (g_last_match_cvar[0] != '\x01' && strcmp(match, g_last_match_cvar) != 0 && match[0]) {
        pthread_mutex_lock(&g_lock);
        snprintf(g_req_match, sizeof(g_req_match), "%s", match);
        g_req_pending = 1;
        pthread_mutex_unlock(&g_lock);
    }
    snprintf(g_last_match_cvar, sizeof(g_last_match_cvar), "%s", match);
}
