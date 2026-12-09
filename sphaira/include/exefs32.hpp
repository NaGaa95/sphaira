#pragma once

#include <switch.h>
#include <functional>
#include <string>
#include <vector>
#include "fs.hpp"

// 32-bit homebrew. hbl only loads 64-bit NROs, so a 32-bit program runs as a
// title's ExeFS override, atmosphere/contents/<program id>/exefs.nsp (its main
// and main.npdm), which its 64-bit NRO installs, usually over the NRO's own
// forwarder. Deleting the NRO or the forwarder leaves the exefs.nsp behind.
//
// An NRO can name itself as the one that installed it in owner.txt, beside the
// exefs.nsp: the NRO's path on one line (sdmc:/switch/...). That is how one
// NRO's programs over titles that are not its sphaira forwarder are found, such
// as an emulator's shortcuts to each of its games.
namespace sphaira::exefs32 {

struct Override {
    u64 id{};
    // atmosphere/contents/<id>/exefs.nsp
    fs::FsPath path{};
    // main.npdm's name, such as "vita32".
    char npdm_name[0x11]{};
    // the nro that installed it, from owner.txt (empty if none).
    std::string owner{};
};

// every exefs.nsp in atmosphere/contents whose main.npdm is for a 32-bit process.
auto Scan(std::vector<Override>& out) -> Result;

// deletes the exefs.nsp and owner.txt, and the folder if nothing else is in it.
// keep_owner: owner.txt stays, for a forwarder that stays installed, so that it
// is still found as one whose nro is gone.
auto Delete(const Override& e, bool keep_owner = false) -> Result;

// the program id of the forwarder "Install Forwarder" makes for the nro at path
// (no extra arguments), see install_forwarder() in owo.cpp.
auto ForwarderId(const fs::FsPath& nro_path) -> u64;

// the programs the nro at nro_path installed: those whose owner.txt names it,
// and the one over its sphaira forwarder. the forwarder's id hashes the path as
// it was spelt then; the sd card ignores case, so it is tried in lower case too.
auto OwnedBy(const fs::FsPath& nro_path, const std::vector<Override>& programs) -> std::vector<Override>;

// the nro whose sphaira forwarder e is installed over, found by its main.npdm
// name (/switch/<name>.nro or /switch/<name>/<name>.nro, as the ports name
// both), for a program whose forwarder and nro are both gone. empty if neither.
auto GuessNro(const Override& e) -> std::string;

// an installed forwarder (a 05... title), 32 or 64-bit, and the nro it starts.
struct Forwarder {
    u64 id{};
    // its title's name.
    std::string name{};
    // the nro it starts, its path on the sd card (empty if that is not known).
    std::string nro{};
    // the sd card says nothing is at that path (not on an error reading it).
    bool nro_missing{};
    // a 32-bit program is installed over it.
    bool is_32bit{};
};

// every installed forwarder. the nro it starts: owner.txt in its
// atmosphere/contents folder, else the nro in nros whose sphaira forwarder it
// is, else the nextNroPath in its romfs (its nca read with the console's keys).
// title::Init() must be held. progress(done, total) stops the scan on failure.
auto ScanForwarders(const std::vector<fs::FsPath>& nros, const std::vector<Override>& programs,
    std::vector<Forwarder>& out, const std::function<Result(s64, s64)>& progress = {}) -> Result;

// the forwarders that start the nro at nro_path.
auto ForwardersOf(const fs::FsPath& nro_path, const std::vector<Forwarder>& forwarders) -> std::vector<Forwarder>;

// whether nothing is at the nro path on the sd card. an error reading the card
// is returned as one, never taken for a missing nro.
auto NroMissing(const std::string& nro, bool& missing) -> Result;

// deletes the forwarder's title, the 32-bit program over it and owner.txt
// (files already gone are fine), and their folder if nothing else is in it.
// title::Init() must be held.
auto DeleteForwarder(const Forwarder& e) -> Result;

} // namespace sphaira::exefs32
