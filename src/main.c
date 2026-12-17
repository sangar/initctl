// ictl is one translation unit: this file includes every other.
#include "cli.c"
#include "job.c"
#include "launchd.c"
#include "manager.c"
#include "systemd.c"
#include "tui.c"
#include "unit.c"

int main(int argc, char **argv)
{
    return cli_main(argc, argv);
}
