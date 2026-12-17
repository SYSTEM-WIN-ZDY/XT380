// SPDX-License-Identifier: Apache-2.0
#include "../user/linux_gui/desktop_entry.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
int main()
{
    linuxgui::DesktopEntry entry;
    const char text[] = "[Desktop Entry]\nType=Application\nName=Demo App\nIcon=demo\n"
        "Exec=\"/path with spaces/app\" --name %c %i %k %F %% \"\"\nPath=/users/example\nTerminal=true\n"
        "[Desktop Action ignored]\nExec=never\n";
    assert(entry.parse(text, sizeof(text)-1) && entry.terminal && !strcmp(entry.directory,"/users/example"));
    char storage[4096], *argv[32]; char a[]="/文 档.txt", b[]="/second", *files[]={a,b,nullptr};
    assert(entry.arguments("/apps/demo.desktop",files,storage,sizeof(storage),argv,32));
    const char *expected[]={"/path with spaces/app","--name","Demo App","--icon","demo","/apps/demo.desktop",
                            "/文 档.txt","/second","%","",nullptr};
    for(unsigned i=0;expected[i];++i)assert(argv[i]&&!strcmp(argv[i],expected[i]));assert(!argv[10]);
    assert(!entry.arguments("/apps/demo.desktop",files,storage,20,argv,32));
    assert(!entry.arguments("/apps/demo.desktop",files,storage,sizeof(storage),argv,4));
    const char *bad[]={"[Desktop Entry]\nType=Link\nName=A\nExec=/bin/a\n",
        "[Desktop Entry]\nType=Application\nName=A\nExec=/bin/a\nHidden=true\n",
        "[Desktop Entry]\nType=Application\nName=A\nExec=/bin/a\nTerminal=1\n",
        "[Desktop Entry]\nType=Application\nName=A\nExec=/bin/a\nExec=/bin/b\n",
        "[Desktop Entry]\nType=Application\nName=A\nExec=/bin/a\nPath=relative\n"};
    for(const char *value:bad)assert(!entry.parse(value,strlen(value)));
    for(const char *command:{"/bin/a %Z","/bin/a \"unterminated","/bin/a %F %u","/bin/a \"%f\"","%f /bin/a"})
    {
        std::string value=std::string("[Desktop Entry]\nType=Application\nName=A\nExec=")+command+"\n";
        assert(entry.parse(value.data(),value.size()));
        assert(!entry.arguments("/demo.desktop",files,storage,sizeof(storage),argv,32));
    }
    const char literal[]="[Desktop Entry]\nType=Application\nName=A\nExec=/bin/a \"$HOME; $(touch nope)\" %f\n";
    assert(entry.parse(literal,sizeof(literal)-1));
    assert(entry.arguments("/demo.desktop",nullptr,storage,sizeof(storage),argv,32));
    assert(!strcmp(argv[1],"$HOME; $(touch nope)")&&!argv[2]);
    puts("Desktop Entry: groups, escaping, argv/field codes, Terminal/Path, bounds and rejection PASS");
}
