#pragma once
// Whether this process was started by zygote_serve. The first fork() it does then
// returns 0: it is its own child.
bool zygote_becomes_child();
// The zygote: serves /dev/socket/zygote and keeps processes ready to become apps.
int zygote_serve(bool start_system_server);
