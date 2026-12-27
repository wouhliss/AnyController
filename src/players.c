/*
 * PS5 users (see players.h).
 *
 * The library is loaded here and not linked: without it, only the player
 * lights of the controllers are missing.
 */

#include "../include/players.h"

#include <dlfcn.h>
#include <stddef.h>
#include <string.h>

typedef int32_t (*init_fn)(void *params);
typedef int32_t (*list_fn)(int32_t list[PLAYERS_MAX]);
typedef int32_t (*front_fn)(int32_t *user);

static list_fn  get_list;
static front_fn get_front;

static bool load(void)
{
    static bool tried;
    void *lib;
    init_fn init;

    if (tried)
        return get_list && get_front;
    tried = true;
    lib = dlopen("/system/common/lib/libSceUserService.sprx", RTLD_NOW);
    if (!lib)
        lib = dlopen("libSceUserService.sprx", RTLD_NOW);
    if (!lib)
        return false;
    init = (init_fn)dlsym(lib, "sceUserServiceInitialize");
    get_list = (list_fn)dlsym(lib, "sceUserServiceGetLoginUserIdList");
    get_front = (front_fn)dlsym(lib, "sceUserServiceGetForegroundUser");
    if (init)
        init(NULL);     /* an error here means that it already was */
    return get_list && get_front;
}

bool players_read(Players *p)
{
    memset(p, 0, sizeof(*p));
    if (!load() || get_list(p->user) != 0)
        return false;
    for (int i = 0; i < PLAYERS_MAX; i++)
        if (p->user[i] == -1)
            p->user[i] = 0;
    if (get_front(&p->front) != 0 || p->front == -1)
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
