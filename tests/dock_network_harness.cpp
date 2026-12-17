#include "../user/dock/dock_network.h"

#include <cassert>
#include <cstring>
#include <initializer_list>

int main()
{
    const char ethernet[] = "[device]\ninterface=e0\nstate=connected\ncarrier=true\n"
                            "\n[connectivity]\nstate=full\n";
    const char wireless[] = "[device]\ninterface=w0\nstate=connected\ncarrier=true\n"
                            "\n[connectivity]\nstate=full\n";
    const char disconnected[] = "[device]\ninterface=w0\nstate=disconnected\n"
                                "\n[connectivity]\nstate=none\n";
    const char configuring[] = "[device]\ninterface=e0\nstate=configuring\n"
                               "\n[connectivity]\nstate=none\n";

    assert(dock_parse_network_status(ethernet) == DOCK_NETWORK_ONLINE_ETHERNET);
    assert(!strcmp(dock_network_icon_path(dock_parse_network_status(ethernet)),
                   "/system/resources/icon/net_full.png"));
    assert(dock_parse_network_status(wireless) == DOCK_NETWORK_ONLINE_WIFI);
    assert(!strcmp(dock_network_icon_path(dock_parse_network_status(wireless)),
                   "/system/resources/icon/wifi.png"));
    assert(dock_parse_network_status(disconnected) == DOCK_NETWORK_OFFLINE);
    assert(dock_parse_network_status(configuring) == DOCK_NETWORK_CONNECTING);

    for (const char *status : {"", "[device]\nstate=connected\n\n[connectivity]\nstate=full\n",
                               "[device]\ninterface=x0\nstate=connected\n\n[connectivity]\nstate=full\n",
                               "[device]\ninterface=w0\nstate=connected-extra\n\n[connectivity]\nstate=unknown\n",
                               "[other]\nstate=connected\ninterface=w0\n\n[connectivity]\nstate=full\n",
                               "[device]\ninterface=w0\ninterface=e0\nstate=connected\n\n[connectivity]\nstate=full\n"})
    {
        const DockNetworkState state = dock_parse_network_status(status);
        assert(state == DOCK_NETWORK_UNKNOWN || state == DOCK_NETWORK_OFFLINE);
        assert(!strcmp(dock_network_icon_path(state), "/system/resources/icon/net_blank.png"));
    }
    return 0;
}
