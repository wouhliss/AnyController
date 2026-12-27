/*
 * Who is signed in on the PS5, and as which player.
 */

#ifndef PLAYERS_H
#define PLAYERS_H

#include <stdbool.h>
#include <stdint.h>

#define PLAYERS_MAX 4

typedef struct {
    int32_t user[PLAYERS_MAX];  /* user of each player, 0: nobody */
    int32_t front;              /* the user in control of the screen, 0: unknown */
} Players;

/* Reads both. False if the PS5 does not say. */
bool players_read(Players *p);

/* 1 to 4, or 0 for a user who is not signed in. */
int player_number(const Players *p, int32_t user);

#endif
