#pragma once

#include <user/permissions.h>

static constexpr const char *XJ380_CTRLMENU_PATH = "/apps/system/ctrlmenu/ctrlmenu.elf";

int xj380_launch_control_center(pcb_t parent, char *argv[]);
int xj380_launch_control_center_with_credentials(pcb_t parent, char *argv[], ProcessCredentialSource source);
