# UA localization — Ukrainian translation (Ukrainizator)

Third-party Ukrainian localization for STALKER Anomaly. Adds a `ukr` language
(translation `.xml` under `configs/text/ukr/`), localized textures, and optional
Ukrainian voice-overs.

- **Text/textures:** Ukrainizator Anomaly (v16-02-25) — by Sosombo / UnDenya
- **Voices:** "Ukrainian Voices" (anomaly_ukrainian-voices v1.2.2). 100% by
  default — our `scripts/xrr_ua_voices.script` points every NPC profile at
  `characters_voice\human_ukr\<voice>\` where a Ukrainian recording exists
  (13 voices incl. ecolog) and leaves vanilla `characters_voice\human\<voice>\`
  otherwise (dolg, monolith, zombied, killer, woman, …). It rewrites the voice
  from dxml's `on_specific_character_init`, on top of whichever profile wins, so
  the pack ships no `configs/gameplay/character_desc_*.xml`: a copy of one would
  drop another mod's profiles (GAMMA's Dux kit) and crash a save holding one. Delete
  the 29 copies the voice pack brings. Also ships scenario /
  trader / dialog / multiplayer / player voices and `scripts/mob_sound.script`
  (vanilla trader-monolog router, data-only delta — routes the UA scenario lines).
  - Carried over from the previous "Additional Ukrainian Voices" mod (the new
    one lacks these, no path conflict):
    `sounds/characters_voice/scenario/agroprom/` (Agroprom commander megaphone). The Monolith wish-granter calls are already in v1.2.2.
- **Activation:** in-game, Options → Language → `ukr`. The Ukrainizator's own
  `configs/localization.ltx` (`language = ukr`) is not staged, so the pack does
  not force the language.
- **Source:** https://www.moddb.com/mods/stalker-anomaly/addons/na245822
  (`Ukrainizator_Anomaly_v16-02-25.zip`) and
  https://www.moddb.com/mods/stalker-anomaly/addons/anomaly-ukrainian-voices
  (`anomaly_ukrainian-voices_1.2.2.7z`)

## ⚠️ Payload is not tracked in git

The Ukrainizator translations/textures and the voice-over packs (~210 MB) are
**gitignored** — they're other authors' redistributable content. Re-fetch them
from their ModDB pages and extract into `gamedata/` to build with `-UA`: from the
Ukrainizator zip only `Ukrainizator Anomaly v16-02-25\gamedata` (not the
`UAH STALKER ANOMALY`, posters or `patch exp framework` folders), and the voice
pack without its `character_desc_*.xml` copies (above). `tools\fetch_mods.ps1
-From <folder>` does both from the two downloaded packages. Our corrected texts
and the carried-over Agroprom sounds are in neither: they come from
`xrr_ua_fixes.zip` on the collaborators-only `Mod Packages` draft release
(`docs/release/ci_release.md`), and without it the script installs the originals
with a warning.

**Tracked here:** this README, our patched `gamedata/scripts/ui_options.script`
and our `gamedata/scripts/xrr_ua_voices.script` (everything else under
`gamedata/` is ignored).

## `ui_options.script` patch (why it's tracked)

`gamedata/scripts/ui_options.script` is **the ship's own** options script with a
one-line change: `ukr` added to the in-game Language dropdown (line ~657,
`content= {{"eng"} , {"ukr"} , {"rus"}}`). Without it, `ukr` is not a valid
selectable language, so the options system rewrites `localization.ltx` back to
`eng` on launch — the language silently never sticks and isn't listed.

It overrides the base game's `ui_options.script` (it ships inside this mod's
packed `db/mods` archive, which loads after the base db), so it must track the
ship's baseline: if the ship's `ui_options.script` changes, re-derive this copy
from `xrRazom/extracted/vanilla_scripts/ui_options.script` and re-apply the
single `content=` edit. Only packed with `-UA`.

## Deployment

Optional. Not deployed by a default build. Enable with the `-UA` switch:

```powershell
.\build.ps1 -UA              # build + deploy installs incl. UA localization
.\build.ps1 -SkipBuild -UA   # text/assets only, incl. UA
.\build.ps1 -Zip -UA         # also fold UA into the release zip
```

The mod is **packed** into `db/mods/11_ua_localization_gamedata.db0` (via
xrCompress + `compressor/build_mod.ltx`) rather than copied loose — one file
instead of ~6000. The `11_` prefix sorts after `00_modded_exes`, and `db/mods`
archives override base game data (LocatorAPI: last-registered wins), so the
packed `ui_options.script` makes `ukr` selectable. Skipped under `-SkipGamedata`.
