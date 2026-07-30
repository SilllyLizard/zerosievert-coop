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

## Security notes
- Hosts accept connections from **Steam friends only** (an allowlist file covers alt
  accounts). Traffic rides Steam's encrypted peer-to-peer network.
- This is a **friends-only** mod with no anti-cheat: anyone you invite is trusted with
  your session. Don't host for people you don't know.

## Notes
- Releases contain the mod's own code and a binary *patch* that rebuilds the modified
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

Source is published for reading, not for reuse: the repository contains the components
written for this mod, and omits the parts that embed ZERO SIEVERT's own code.

This is an unofficial mod, not endorsed by or affiliated with the developer of
ZERO SIEVERT, who cannot provide support for it.
