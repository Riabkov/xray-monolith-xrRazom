#pragma once

// pSettings never reads the $game_config$\xrr_rewrites\*.ltx files, so the HELLO
// fingerprint and manifest list them here: "xrr_rewrites\<name>.ltx", lowercased and sorted.
void xrr_rewrite_file_keys(xr_vector<xr_string>& out);
