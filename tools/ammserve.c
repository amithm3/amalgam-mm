/* ammserve: the manager's UI and API on a desktop, over local folders (the PS5 host serves the same thing).
 *
 *   ammserve [-r registry] [-p plugins] [-s settings.json] [-b build] [-P port] [--lan]
 *
 * Opens http://127.0.0.1:<port>/ (default 6170); --lan listens on every interface. */
#include "../host/server.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
  struct amm_server s = {0};
  s.registry = "registry"; s.plugins = "plugins"; s.settings = "settings.json";
  int port = 6170, lan = 0;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "-r") && i + 1 < argc) s.registry = argv[++i];
    else if (!strcmp(argv[i], "-p") && i + 1 < argc) s.plugins = argv[++i];
    else if (!strcmp(argv[i], "-s") && i + 1 < argc) s.settings = argv[++i];
    else if (!strcmp(argv[i], "-b") && i + 1 < argc) s.build = argv[++i];
    else if (!strcmp(argv[i], "-P") && i + 1 < argc) port = atoi(argv[++i]);
    else if (!strcmp(argv[i], "--lan")) lan = 1;
    else { fprintf(stderr, "usage: ammserve [-r registry] [-p plugins] [-s settings.json] [-b build] [-P port] [--lan]\n"); return 2; }
  }
  if (amm_server_reload(&s)) fprintf(stderr, "note: %s\n", s.error);
  printf("Amalgam Mod Manager: http://%s:%d/\n", lan ? "<this machine>" : "127.0.0.1", port);
  fflush(stdout);
  if (amm_server_run(&s, port, lan)) { perror("listen"); return 1; }
  return 0;
}
