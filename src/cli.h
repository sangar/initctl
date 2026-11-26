#pragma once

// cli_main runs ictl with its command-line arguments and returns the exit
// status: 0 on success, 1 when the command failed, 2 on a usage error.
int cli_main(int argc, char **argv);
