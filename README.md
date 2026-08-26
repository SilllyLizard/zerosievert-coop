# ZERO Sievert Co-op

Host-authoritative co-op mod for ZERO Sievert. Play raids with friends over Steam —
join by Steam ID or just click **Join Game** on your friend's name in the Steam friends list.

## Installing (first time)
Get the install zip from the host (it patches your own game files and backs everything up).
After that, **updates are automatic**: the game tells you when an update has downloaded,
and it applies itself when you close the game. The main menu shows the version you are
running, e.g. `SilllyLizard's multiplayer V0.8.5`.

## What's synced
Position/aim/gear, shared raids on identical maps, host-authoritative enemies and loot,
shared quest progression, downs/revives/corpses, trading, pings, spectating, item-use
animations and sounds, enemy grenades, and stalker raider squads that hunt each player
(scaled to their wealth or their gear, tunable in the difficulty screen). 2-8 players
(3 tested).

## Difficulty — read this before installing

**This mod is extremely difficult by default.** Every raid opens with a wave of Bigs and
raiders spawned on top of each player, regardless of your difficulty settings. You will
almost certainly die and lose the gear you brought in. That is intentional.

**To play without it:** on the main menu a prompt asks for a password. Entering the correct
one unlocks easy mode permanently on that machine — the opening wave is switched off and the
mod plays as it always has. You only need to type it once.

**To get the password, contact SilllyLizard** — open an
[issue on this repository](https://github.com/SilllyLizard/zerosievert-coop/issues) and ask,
and I will send it to you. It is free and I am not going to turn anyone down; I just like
knowing who is playing.

Closing the prompt, or entering the wrong password, leaves hard mode on.

In co-op the **host's** setting is the one that counts, the same as every other difficulty
option here — so if the host is on hard, everyone is.

## Security notes
- Hosts accept connections from **Steam friends only** (an allowlist file covers alt
  accounts). Traffic rides Steam's encrypted peer-to-peer network.
- This is a **friends-only** mod with no anti-cheat: anyone you invite is trusted with
  your session. Don't host for people you don't know.

## Notes
- Releases contain the mod's own binaries and a binary *patch* that rebuilds the modified
  data.win from a vanilla copy. The patch itself carries no game content.
- A few interface (`.ui`) files ship as modified copies of the game's own, because the
  mod installs by replacing them. Those remain the property of the game's developer;
  the installer backs up the originals and the uninstall script restores them.
- Uninstall: run the UNINSTALL script from the install zip; it restores every backup.

## License
All rights reserved. See [LICENSE](LICENSE) for the full terms.

The mod is free to download and play, for any number of players. It may not be
redistributed, re-uploaded (including to the Steam Workshop), sold, bundled with
anything monetised, or stripped of credit, and derivative works are not permitted.
Requests for anything the licence does not cover can be raised as an issue.

This is an unofficial mod, not endorsed by or affiliated with the developer of
ZERO SIEVERT, who cannot provide support for it.
