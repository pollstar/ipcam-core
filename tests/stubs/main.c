/*
 * main for make check: parse the settings and write the full status. No threads, ports or files other than
 * argv[1], so the sets run in parallel and on the working machine.
 *
 *   vrec <status file>     "config" — to stdout
 */
#include "core/core.h"

int vrec_main(int argc, char **argv);

int main(int argc, char **argv)
{
    char *args[] = { argv[0], "-c", "", "-S", argc > 1 ? argv[1] : "", "-T", NULL };
    int i;

    if (argc != 2 || vrec_main(6, args))
        return 1;
    npipes = NPIPES;
    for (i = 0; i < npipes; i++)
        pipe_init(&pipes[i], i);
    remove(cfg.status);
    status_write("starting");
    return 0;
}
