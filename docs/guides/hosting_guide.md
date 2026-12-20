# xrRazom: installing, hosting and joining

How to install a release, host a co-op session and join one. **†** marks what has not been
confirmed in-game.

## Requirements

- **S.T.A.L.K.E.R. Anomaly 1.5.3**, plain or G.A.M.M.A.
- **Windows 10 1903 or newer**, and the latest x64 Visual C++ Redistributables. Both are
  inherited from the Modded Exes engine that xrRazom is built on.
- **The same xrRazom release and the same mods on every machine.** The host compares versions
  and configuration when a player connects and turns away anyone who differs (see
  [Troubleshooting](#troubleshooting)).
- **Steam, for Steam sessions.** A Steam session is joined from the friends list and needs no
  port forwarding. Without Steam, only IP sessions work (LAN, or an address you can reach). The
  release identifies itself to Steam as S.T.A.L.K.E.R.: Call of Pripyat (`bin\steam_appid.txt`),
  so a Steam session needs that game on every player's Steam account †. IP sessions do not.

A session is the host plus up to four other players. The host sets the limit; the default
allows three others. Sessions of more than three players in total are †.

## Install

Download the release zip from the
[ModDB page](https://www.moddb.com/mods/xrrazom-stalker-anomaly-co-op), in the Slim or Full bundle. It
contains:

| Folder | What it is | Where it goes |
| --- | --- | --- |
| `Anomaly\bin\`, `Anomaly\gamedata\` | the engine and its companion scripts | the game folder, always by hand |
| `gamedata\` | xrRazom itself, with the bundled xAGNA animations | the game folder, or an MO2 mod |
| `options\<name>\` | Full Bundle only: MCM, FDDA, the Ukrainian translation and voices | optional, the same way as `gamedata\` |
| `gamma\gamedata\` | GAMMA-only fixes (today: the GFY weapon-placement fix) | installed by the MO2 wizard on a G.A.M.M.A. answer |
| `fomod\` | the Mod Organizer 2 installer | read by MO2 |

The Slim and Full bundles have the same binaries and the same co-op files. Full only adds the
optional mods. None of those add-ons changes the configuration the mod check compares, so a Slim
player and a Full player should be able to share a session †.

Before the first launch with the new exes, delete the shader cache once in the Anomaly launcher.

### With Mod Organizer 2 (and G.A.M.M.A.)

1. Copy `Anomaly\bin` and `Anomaly\gamedata` from the zip into your game folder, overwriting.
   MO2 cannot do this for you: the engine files must sit in the real game folder.
2. In MO2, **Install a new mod from an archive** and pick the zip. The wizard asks:
   - **Engine files.** Tick both boxes once step 1 is done.
   - **Your install.** Anomaly or G.A.M.M.A. **Everyone in a session must give the same answer.**
     The G.A.M.M.A. answer installs the GAMMA-only fixes, and that changes what the mod check
     compares.
   - **Add-ons** (Full Bundle only). Untick MCM if you already have it. On G.A.M.M.A. all three
     add-ons are switched off: GAMMA ships its own MCM and FDDA, and the Ukrainian translation is
     not safe there yet.
3. Tick **xrRazom Co-op** in MO2's left-hand list, then right-click it → **Send to… → Highest
   priority**.

When MO2 says the mod already exists, choose **Replace**. Merge keeps the old version's files †.

A GAMMA update through its launcher restores the stock exes. Repeat step 1 after every GAMMA
update.

### Without MO2

Copy the contents of the zip's `Anomaly\` folder into your game folder. Then copy the zip's
`gamedata\` into the game folder, and then the contents of any `options\<name>\` you want.
Overwrite when asked.

### Updating

Read the release notes before installing over an older version. A release that removes a
script names the files to delete †, because an old copy left in `gamedata\scripts` keeps
loading.

## Host a session

1. At the main menu, open **Settings → xrRazom Co-op → Hosting** and tick **Host session on game
   start**. With Steam running, **Host via Steam ID (P2P)** (on by default) makes it a Steam
   session. Untick it to host by IP on the **LAN port** (UDP, default 27015).
2. Start a new game or load a save. The session opens when you are in the world, and a tip
   confirms it: *Steam co-op hosting active*, or *LAN server started on port …*. It opens once per
   load, so set the option before you load.
3. Tell the others how to reach you:
   - **Steam session:** they need to be on your Steam friends list. A Steam session opens no IP
     port, so nobody can join it by IP.
   - **IP session:** give them your IP address and the port. Over the internet, the port must be
     forwarded on your router †.

## Join a session

Start Anomaly and stay at the main menu. Then:

- **Steam:** open the Steam friends list, right-click the host and choose **Join Game**. Launching
  Anomaly from Steam's Join Game when the game is not already running is †. Join Game while you are
  in a game is refused, so that game is not lost: a tip asks you to quit to the main menu and join
  from there †. Save first if you were playing alone.
- **IP:** click **Connect to Session**, enter the host's address as `IP:port` and press OK. The
  default port is 27015, so a host on the default needs only the IP. The address must be a
  numeric IPv4 address. A host name gives *Invalid server address*. **Remember this address**
  fills the box in next time.

*Connecting…* shows while the host checks your install. Then:

- **First time with this player name:** pick a faction, then load into the host's level. A few
  seconds later the host autosaves, even where save rules such as campfire saving would refuse a
  save, so a reload keeps the new character.
- **A name the host already knows:** you get that character back, with its gear, where you
  left it if that is on the host's current level, otherwise next to the host.

Your player name (**Settings → xrRazom Co-op → Player**) is your identity in the host's save. A
different name starts a new character, and a name already in use is refused.

## Settings

Everything is in **Settings → xrRazom Co-op**, on four pages.

**Player**: your own settings, on every machine.

| Setting | Default | |
| --- | --- | --- |
| Player name | `Player` | your nickname, and your character's key in the host's save |
| Show player markers on PDA map | on | a map spot for each player |
| Show player nameplates | on | names above the other players |
| Show other players' health bars | on | a player list with health in the top-right of the HUD |
| Show connection warnings | on | an on-screen warning when the connection degrades |
| Ping tag lifetime (s) | 60 | how long your ping tag stays up |

**Sound**: chat and voice, on every machine.

| Setting | Default | |
| --- | --- | --- |
| Text chat / Chat sound | on / on | co-op chat, and a blip on incoming messages |
| Voice chat | on | talk to the other players while holding the voice key, and hear them from their position, or over the radio when they are too far away (the host's Radio rule); off = you neither send nor hear voice † |
| Microphone | `default` | the recording device; `default` follows the Windows default, and a device no longer connected falls back to it |
| Voice volume (%) | 100 | how loud other players' voices are for you, 0–200; independent of the effects volume |
| Radio volume (%) | 80 | how loud a player heard over the radio is, 0–100, on top of the voice volume † |
| Radio noise (%) | 100 | how much of the radio's own hiss and its static burst at the start and end of a transmission you hear, 0–100; at 0 the radio is a clean, narrow-band voice. Radio interference is heard in full at any value † |
| Microphone volume (%) | 100 | how much your own microphone is amplified before it is sent, 0–300 |
| Voice mode | Push to talk | Push to talk: your voice is sent while you hold the voice key. Open microphone: it is sent whenever you speak, and the voice key mutes and unmutes your microphone; use headphones, or the others hear themselves back through your microphone |
| Open microphone sensitivity | 50 | how readily an open microphone starts sending, 0–100: higher catches quieter speech and more noise, lower needs clearer speech; the microphone test lets you hear it. Greyed out with push to talk † |
| Noise suppression | on | filters keyboard, fan and other background noise out of your microphone before it is sent |
| Test microphone | — | a button: you hear your own microphone as the others would, and nothing is sent; press again to stop. While Settings are open, a changed microphone or volume applies at once, and cancelling undoes it. It stops when you leave Settings |

The ping tag, chat, voice and gesture wheel keys have no default binding. Bind them under **Settings → Control →
Keybinds**, group **xrRazom Co-op**; the voice key is **Co-op voice chat (talk / mute)**. In push to
talk you hold it to talk; with an open microphone each press switches your microphone off and on,
shown by a red microphone under the party panel while it is off. A muted microphone stays muted
until the session ends or you switch to push to talk. In
chat, `/mute <nick>` silences a player for you until the session ends and `/unmute <nick>` undoes
it; neither is sent to anyone. Hold the gesture key and click a gesture to play it: the others see it,
and you see yourself in third person. Moving or pressing almost any other key ends it.

**Hosting**: used only when you host.

| Setting | Default | |
| --- | --- | --- |
| Host session on game start | off | open a session when you enter the world |
| Host via Steam ID (P2P) | on | Steam session; off = IP session on the LAN port |
| LAN port | 27015 | UDP port of an IP session |
| Max players | 3 | how many players may join (1–4), not counting the host |

**Session rules**: the host's values apply to everyone. A joined player sees the host's values,
greyed out.

| Setting | Default | |
| --- | --- | --- |
| Friendly fire | off | players can hurt each other |
| Wounded state and rescue | on | a lethal hit leaves a player crawling until a teammate rescues them; off = death as in solo |
| Rescue requires a medkit | on | a rescue spends one of the rescuer's medkits and gives its effects |
| Allow player save/load | on | joined players may ask the host to save or load (below) |
| Sync quest teleports | on | a quest or dialog teleport takes nearby teammates along |
| Teleport follow radius (m) | 30 | how near a teammate must be to the one teleported; 0 = the whole level |
| Require whole party for fast travel | on | fast travel needs everyone within the gather radius |
| Party gather radius (m) | 10 | that radius, which also applies to time-skip books |
| Voice range (m) | 30 | how far a player's voice carries directly, 5–100 |
| Radio | on | a player too far away or behind walls to hear directly is heard over the radio, at any distance; off = beyond the voice range a player is not heard at all † |
| Radio interference | on | the radio hisses, crackles and drops out for a player in a radiation field, on radioactive ground or near an electric anomaly, and for everyone during an emission or psi-storm; whoever hears that player over the radio hears it too. Voices heard directly are never affected; off = the radio keeps only its normal hiss † |

The host's fast-travel and backpack-travel settings under **Settings → Gameplay** also apply to
everyone.

## Saves and level changes

- **Only the host saves.** On a joined player, quicksave asks the host to save, and quickload or
  the menu's **Last save** asks the host to reload its last save, which reloads everyone. Both
  need **Allow player save/load**. The menu's Save and Load buttons stay greyed for a joined
  player.
- **Don't play on from a joined player's own autosave.** The game writes one at level changes,
  but it is a copy of the host's world, not a full game.
- **Level changes move the whole party.** The host's level change takes everyone along. A joined
  player's level changer asks the host, which then moves everyone. Nobody moves while a player is
  still loading in. The game says who it is waiting for.
- **The host leaving ends the session.** Joined players return to the main menu.
- **Personal Adjustable Waypoint (GAMMA) is off in co-op.** Its pins would exist on one machine
  only. Use map marks instead: right-click the PDA map, and every player sees the mark in your
  colour.

## Troubleshooting

| Message on the joining player | Cause and fix |
| --- | --- |
| *Your xrRazom version doesn't match the host's* | a different network protocol, usually a different xrRazom release. Everyone installs the same one |
| *Your mods don't match the host's* | the merged configuration differs: another mod set, a mod missing, or a different G.A.M.M.A. answer in the installer. Both machines' logs list the differing files |
| *Your game world doesn't match the host's* | the installs were built from different spawn data, e.g. a different `all.spawn` |
| *Your install has the same network identity as the host's* | one install was copied from the other. Delete `appdata\xrrazom_lan_id.bin` in the joining game folder and restart |
| *The session is full* | the host's **Max players** is reached |
| *That player name is already in use in this session* | change **Player name** |
| *Invalid server address* | the address is not `IPv4` or `IPv4:port` |
| *xrRazom: a co-op session can only be joined from the main menu* | you chose Join Game while in a game. Quit to the main menu (saving first if you play alone) and join again |
| *Connection failed* / *Connection to host was lost* | the host is unreachable or quit. For IP sessions, check the address, the port and the host's firewall |

On the host:

- ***xrRazom: failed to start server***: the LAN port is already in use, or co-op networking could
  not start (the log says why). Without Steam, a Steam session falls back to an IP session
  rather than failing. The session is retried on the next load.
- **No tip at all after loading**: **Host session on game start** was off.

When reporting a problem, attach both players' logs: `appdata\logs\xray_<windows user>.log` in each
game folder. Quit through the main menu first: the log is complete only after a clean exit, and
the next launch overwrites it.
