#pragma once
#include "game.h"

// One bell = everything a player does at a dock, hands-free: top off the tank,
// take the guild tow if truly stranded, fly a contract, refuel on the payout,
// and shop the dock's two-item outfitter. Fills g_last like win_flight did.

extern char g_auto_from[NAME_LEN];   // short names of the leg just flown
extern char g_auto_to[NAME_LEN];

int  auto_pick_offer(int dispatch, int selected);   // offer index to fly
void auto_refuel(void);
bool auto_buy_upgrade(int strategy);
int  auto_run_bell(int dispatch, int upgrades, int selected);  // returns offer flown
