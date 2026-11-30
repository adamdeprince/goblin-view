#pragma once
#include "dv.hpp"

using dv_wire_fields = std::map<std::string, std::string>;
void dv_access_program(dv_window *, const std::string &, dv_wire_fields);
void dv_access_reply(dv_peer *, const std::string &, dv_wire_fields);
void dv_access_paint(dv_peer *, bool repainted);
void dv_access_screen_changed(dv_window *);
void dv_access_image_changed(dv_window *, unsigned);
void dv_access_forget(dv_window *);
void dv_access_detach(dv_peer *);
bool dv_silkie_peer_offers(const dv_peer *, const char *);
std::vector<std::pair<unsigned, unsigned>> dv_access_placements(dv_window *, const dv_view &, unsigned);
std::vector<std::string> dv_access_save(dv_window *);
std::vector<std::string> dv_access_save(dv_peer *);
void dv_access_restore(dv_window *, const char *);
void dv_access_restore(dv_peer *, const char *);
void dv_access_restore_labels(dv_window *);
