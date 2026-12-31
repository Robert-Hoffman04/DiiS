// Looks for a newer DiiS release on GitHub and installs it in place (libwiiupdate, the libwiiupdate/ submodule).
//
// The check runs on a thread of its own while the library menu is up; when it finds a newer release the menu opens a popup
// (gui_update.cpp) that offers to install it. It is stopped when a game starts. Turned off by "Check for updates" in the
// settings (config.ini: checkupdates = Off), and then DiiS never goes on the network by itself.
#ifndef DIIS_UPDATE_H
#define DIIS_UPDATE_H

// After libInit(): starts the check unless the setting is off. argv0: where DiiS was started from, which is the folder the
// update goes into (sd:/apps/DiiS/boot.dol). Does nothing a second time.
void diisUpdateStart(const char *argv0);
// True once, when the check has found a newer release.
bool diisUpdateNotice();
// A game starts: a check that is still running is given up.
void diisUpdateStop();

#endif
