#ifndef LAN_MATCH_H
#define LAN_MATCH_H

#include <stddef.h>
#include <stdint.h>

/* LAN mode: a server that FPSChallenge did not start binds itself to a match from the game
 * (see lan_match.c). */

/* the log tailer thread */
void lan_match_poll(void);                  /* once a second: lan.cfg, rcon requests */
void lan_match_log_line(const char *line);  /* every games_mp.log line: the chat commands */

/* the game thread (vmMain wrapper) */
void lan_match_game_init(uintptr_t game_base);
void lan_match_frame(void);

/* lan.cfg `lan_api_base`, "" when not set (cod1plus.c then uses COD1PLUS_API_BASE / FPSChallenge) */
const char *lan_match_api_base(void);

/* cod1plus.c, called from the tailer thread: bind / unbind / describe the match (msg = the
 * line shown in the game). bind returns 0 on success. */
int  cod1plus_bind_match(const char *id, char *msg, size_t msz);
void cod1plus_unbind_match(char *msg, size_t msz);
void cod1plus_match_status(char *msg, size_t msz);

#endif
