/*
 * PS5 users (see players.h).
 *
 * The library is linked, as in other payloads. Loading it with dlopen() and its
 * full path skips the SDK's sceSysmoduleLoadModuleInternal() step, and the
 * version that did (0.4.1-beta.2) stopped as soon as Bluetooth was open.
 */

#include "../include/players.h"

#include <string.h>

int32_t sceUserServiceInitialize(void *params);
int32_t sceUserServiceGetLoginUserIdList(int32_t list[PLAYERS_MAX]);
int32_t sceUserServiceGetForegroundUser(int32_t *user);

bool players_read(Players *p)
{
    static bool started;

    if (!started) {
        int32_t priority = 256;
        started = true;
        sceUserServiceInitialize(&priority);    /* an error means that it already was */
    }
    memset(p, 0, sizeof(*p));
    if (sceUserServiceGetLoginUserIdList(p->user) != 0)
        return false;
    for (int i = 0; i < PLAYERS_MAX; i++)
        if (p->user[i] == -1)
            p->user[i] = 0;
    if (sceUserServiceGetForegroundUser(&p->front) != 0 || p->front == -1)
        p->front = 0;
    return true;
}

int player_number(const Players *p, int32_t user)
{
    for (int i = 0; user && i < PLAYERS_MAX; i++)
        if (p->user[i] == user)
            return i + 1;
    return 0;
}
