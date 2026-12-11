#include "stdafx.h"

using namespace std;

int MAX_USERS = kDefaultMaxUsers;
int MAX_ROOM = kDefaultMaxUsers / 4;
std::unique_ptr<Player[]> arr_player(new Player[kDefaultMaxUsers]);
std::unique_ptr<LOBBY_ROOM[]> arr_lobby(new LOBBY_ROOM[kDefaultMaxUsers / 4]);

void SetCapacity(int max_users)
{
    MAX_USERS = max_users < 4 ? 4 : max_users / 4 * 4;
    MAX_ROOM = MAX_USERS / 4;
    arr_player.reset(new Player[MAX_USERS]);
    arr_lobby.reset(new LOBBY_ROOM[MAX_ROOM]);
}
ServerStats g_stats;
slog::Logger g_log;
