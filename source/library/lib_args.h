/****************************************************************************
 * DiiS - lib_args.h
 *
 * The game named by the arguments DiiS was started with (WiiFlow plugins,
 * forwarders, meta.xml <arguments>, wiiload). No Wii dependency, so
 * tools/library-test builds it on the host.
 *
 *   one argument    <dev>:/<folder>/<file>
 *   two in a row    <dev>:/<folder>   <file>      (WiiFlow: {device}:/{path}|{name})
 ***************************************************************************/
#ifndef DIIS_LIB_ARGS_H
#define DIIS_LIB_ARGS_H

#include <string>

// `p` as DiiS writes paths: '/' only, no doubled ones, "sd:/..." or "usb:/..." (also from "USB1:", which is what
// WiiFlow calls the USB drive it starts a .dol from).
std::string libArgPath(const char *p);

// The first argument after argv[0] that names a game file (.nds, .gba; .zip and .7z too, to say that those don't
// open), with the folder from the argument before it if it has none of its own. "" if there is none. Every other
// argument is ignored. argc 0 and argv NULL are fine.
std::string libArgGame(int argc, const char *const *argv);

#endif // DIIS_LIB_ARGS_H
