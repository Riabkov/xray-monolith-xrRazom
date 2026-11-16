#pragma once

class XrrNetManager;

// A role context is proof of the role: only an entry point (an engine hook, the
// tick, the dispatcher, a Lua bind) asks an accessor for one, and the functions
// under it take the context instead of testing the role again. The role cannot
// change while one is held: a session starts and ends only between entries.
struct XrrHost { XrrNetManager& net; };
struct XrrPeer { XrrNetManager& net; };

// Null unless this process hosts a session, with or without peers.
XrrHost* xrr_host();
// Null unless this process is a peer with a live link to its host.
XrrPeer* xrr_peer();
