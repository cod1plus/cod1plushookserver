/*
 * lan_match.c - LAN mode: a local server binds itself to a FPSChallenge match from the game.
 *
 * On FPSChallenge's own servers the orchestrator starts cod_lnxded with "+match create <id>"
 * and cod1plus.c fetches the match (teams, roster, api_url) before the first frame. At a LAN
 * the servers are local and run all day, match after match: an admin binds the running server
 * to the next match instead.
 *
 *   ./lan.cfg (next to matchdata.cfg, re-read when it changes):
 *       lan_mode     1                         the chat commands are on from the start
 *       lan_admins   "login1,login2,ip:192.168.1.20"
 *                                              who may use them: FPSChallenge logins (the
 *                                              `login` the 1.6X client sends) or client IPs
 *       lan_api_base "http://..."              optional: another FPSChallenge API (tests)
 *
 *   In the game, admins only (say or say_team):
 *       !startlanmatch / !stoplanmatch         LAN mode on / off for this server
 *       !match <id>                            fetch match <id> from FPSChallenge, bind to it:
 *                                              teams, roster, results posted to that match
 *       !match                                 which match is bound
 *       !endmatch                              unbind (matchdata.cfg kept as matchdata.cfg.<id>.done)
 *
 *   By rcon (the rcon password is enough):
 *       rcon set cod1x_lan 1|0                 LAN mode on / off
 *       rcon set cod1x_match <id>|end          bind / unbind (implies LAN mode)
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
#include "match_stats.h"     /* cod1plus_client_uuid */

#define TAG "[lan]"
#define LAN_CFG_PATH "./lan.cfg"

#define VA_SV_SEND_SERVER_COMMAND 0x080920de   /* (client_t *cl or NULL = all, int, fmt, ...) */
#define VA_SVS_CLIENTS            0x083ccd90   /* client_t *svs.clients */
#define CLIENT_SIZE               0x5a9b4
#define C_STATE                   0x00000      /* >= 2 connected */
#define C_ADDR_TYPE               0x52948      /* netchan.remoteAddress.type: 4 = NA_IP */
#define C_ADDR_IP                 0x5294c      /* ... its 4 address bytes */
#define NA_IP                     4
#define MAX_SLOTS                 64

#define RVA_CVAR_STRING           0x067b78     /* trap_Cvar_VariableStringBuffer(name, buf, size) */
#define RVA_LEVEL                 0x18f220
#define L_TIME                    0x1e8

typedef void (*sv_send_server_command_t)(void *cl, int type, const char *fmt, ...);
typedef void (*cvar_string_t)(const char *name, char *buf, int size);

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

/* lan.cfg */
static time_t g_cfg_mtime = -1;
static int    g_file_lan_mode;
static char   g_admins[1024];
static char   g_api_base[256];
static int    g_lan_on;                 /* lan.cfg, !startlanmatch or rcon */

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
static char      g_last_lan_cvar[16] = "\x01", g_last_match_cvar[64] = "\x01";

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

/* ------------------------------------------------------------------ lan.cfg */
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
        if (g_cfg_mtime != 0) {            /* gone (or never there): nothing from the file */
            g_cfg_mtime = 0;
            g_file_lan_mode = 0;
            g_admins[0] = 0;
            g_api_base[0] = 0;
        }
        return;
    }
    if (st.st_mtime == g_cfg_mtime) return;
    g_cfg_mtime = st.st_mtime;
    FILE *f = fopen(LAN_CFG_PATH, "r");
    if (!f) return;
    int mode = 0;
    char admins[1024] = "", api[256] = "", line[1200];
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || (p[0] == '/' && p[1] == '/') || !*p) continue;
        char *sp = p + strcspn(p, " \t");
        if (!*sp) continue;
        *sp++ = 0;
        trim(sp);
        if (!strcasecmp(p, "lan_mode")) mode = atoi(sp) != 0;
        else if (!strcasecmp(p, "lan_admins")) snprintf(admins, sizeof(admins), "%s", sp);
        else if (!strcasecmp(p, "lan_api_base")) snprintf(api, sizeof(api), "%s", sp);
    }
    fclose(f);
    g_file_lan_mode = mode;
    snprintf(g_admins, sizeof(g_admins), "%s", admins);
    snprintf(g_api_base, sizeof(g_api_base), "%s", api);
    if (mode) g_lan_on = 1;
    printf("%s lan.cfg: LAN mode %s, admins \"%s\"%s%s\n", TAG, mode ? "on" : "off", admins,
           api[0] ? ", API " : "", api);
    fflush(stdout);
}

/* ------------------------------------------------------------------ admins */
static int client_ip(int slot, char *out, size_t sz)
{
    const char *clients = *(const char *const *)VA_SVS_CLIENTS;
    if (!clients || slot < 0 || slot >= MAX_SLOTS) return 0;
    const char *c = clients + (size_t)slot * CLIENT_SIZE;
    if (*(const int *)(c + C_STATE) < 2 || *(const int *)(c + C_ADDR_TYPE) != NA_IP) return 0;
    const unsigned char *ip = (const unsigned char *)(c + C_ADDR_IP);
    snprintf(out, sz, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
    return 1;
}

static int is_admin(int slot)
{
    char login[64] = "", ip[32] = "", list[1024];
    cod1plus_client_uuid(slot, login, sizeof(login));
    client_ip(slot, ip, sizeof(ip));
    snprintf(list, sizeof(list), "%s", g_admins);
    for (char *tok = strtok(list, ","); tok; tok = strtok(NULL, ",")) {
        trim(tok);
        if (!*tok) continue;
        if (!strncasecmp(tok, "ip:", 3)) {
            if (ip[0] && !strcmp(tok + 3, ip)) return 1;
        } else if (login[0] && !strcasecmp(tok, login)) {
            return 1;
        }
    }
    return 0;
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

static void command(int slot, const char *name, const char *text)
{
    char cmd[32] = "", arg[64] = "";
    if (text[0] != '!') return;
    sscanf(text + 1, "%31s %63s", cmd, arg);
    if (strcasecmp(cmd, "startlanmatch") && strcasecmp(cmd, "stoplanmatch") &&
        strcasecmp(cmd, "match") && strcasecmp(cmd, "endmatch"))
        return;                                              /* not ours (PAM, plugins...) */
    if (!g_admins[0]) {
        reply("%s: no admin set in lan.cfg (lan_admins) - use rcon cod1x_match <id>", name);
        return;
    }
    if (!is_admin(slot)) {
        reply("%s: !%s is for the LAN admins", name, cmd);
        printf("%s refused !%s from slot %d (%s): not in lan_admins\n", TAG, cmd, slot, name);
        return;
    }
    if (!strcasecmp(cmd, "startlanmatch")) {
        g_lan_on = 1;
        reply("LAN mode ON - !match <id> binds this server to a FPSChallenge match");
        return;
    }
    if (!strcasecmp(cmd, "stoplanmatch")) {
        g_lan_on = 0;
        reply("LAN mode OFF%s", g_file_lan_mode ? " (lan.cfg turns it back on when it changes)" : "");
        return;
    }
    if (!g_lan_on) { reply("LAN mode is off - !startlanmatch first"); return; }
    if (!strcasecmp(cmd, "endmatch")) { do_unbind(); return; }
    if (!arg[0]) {
        char msg[200];
        cod1plus_match_status(msg, sizeof(msg));
        reply("%s", msg);
        return;
    }
    do_bind(arg);
}

/* "  12:34 say;<guid>;<slot>;<name>;\x15<text>" (also say_team / sayteam) */
void lan_match_log_line(const char *line)
{
    const char *p = line;
    while (*p == ' ') p++;
    while (isdigit((unsigned char)*p) || *p == ':') p++;
    while (*p == ' ') p++;
    if (strncmp(p, "say;", 4) && strncmp(p, "sayteam;", 8) && strncmp(p, "say_team;", 9)) return;
    p = strchr(p, ';') + 1;                        /* guid */
    p = strchr(p, ';');
    if (!p) return;
    const int slot = atoi(p + 1);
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
        if ((unsigned char)*t >= 0x20) text[o++] = *t;  /* the \x15 marker and colour bytes out */
    text[o] = 0;
    if (text[0] == '!') command(slot, name, text);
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
    g_base = game_base;
    g_next_ms = 0;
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
    /* rcon: cod1x_lan / cod1x_match, once a second */
    const int now = *(const int *)(g_base + RVA_LEVEL + L_TIME);
    if (now < g_next_ms && g_next_ms - now < 5000) return;
    g_next_ms = now + 1000;
    char lan[16] = "", match[64] = "";
    ((cvar_string_t)(g_base + RVA_CVAR_STRING))("cod1x_lan", lan, sizeof(lan));
    ((cvar_string_t)(g_base + RVA_CVAR_STRING))("cod1x_match", match, sizeof(match));
    if (g_last_lan_cvar[0] != '\x01' && strcmp(lan, g_last_lan_cvar) != 0 && lan[0]) {
        g_lan_on = atoi(lan) != 0;
        reply("LAN mode %s (rcon)", g_lan_on ? "ON" : "OFF");
    }
    if (g_last_match_cvar[0] != '\x01' && strcmp(match, g_last_match_cvar) != 0 && match[0]) {
        g_lan_on = 1;
        pthread_mutex_lock(&g_lock);
        snprintf(g_req_match, sizeof(g_req_match), "%s", match);
        g_req_pending = 1;
        pthread_mutex_unlock(&g_lock);
    }
    snprintf(g_last_lan_cvar, sizeof(g_last_lan_cvar), "%s", lan);
    snprintf(g_last_match_cvar, sizeof(g_last_match_cvar), "%s", match);
}
