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
- Releases here contain the mod's own code and a binary *patch* that rebuilds the
  modified data.win from **your** vanilla copy — no game content is distributed.
- Uninstall: run the UNINSTALL script from the install zip; it restores every backup.

## License
See [LICENSE](LICENSE). Short version: **free to download and play, with as many friends
as you like. Please don't redistribute it, re-upload it (including to the Steam Workshop),
sell it, or strip the credit.** Want to do something the license doesn't cover? Open an
issue and ask — the answer may well be yes.

This is an unofficial mod, not endorsed by or affiliated with the developer of
ZERO SIEVERT. Please don't ask them for support with it.
