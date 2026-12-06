# Apple Music on the TempoTec V1

Native Apple Music streaming with FairPlay decryption running **on the device itself**. A normal Apple ID signs in from the player's own settings page -- Apple ID, password, and the six-digit two-factor code typed on the V1's keyboard. No app-specific password, no third-party anisette server, no PC in the loop: the sign-in, the catalog, the playback dispatch, the FairPlay key exchange and the sample decryption all happen on the V1.

## Requirements

- An **Apple Music subscription** (the catalog browse and the thirty-second previews work without one; full tracks decrypt subscriber streams only).
- Wi-Fi on the V1.
- The card's playback engine (see [The guest environment](#the-guest-environment)) -- downloaded by the player itself the first time.

## Setup

1. Enable **Apple Music** under **Settings → Plugins** if it is not already on.
2. Open **Streaming → Apple Music → Wrapper settings** and sign in with your **Apple ID**. When Apple shows the two-factor prompt, type the code from your other device and send it.
3. The account row shows whose session is live; **Sign out** ends it and clears the remembered credentials if **Remember password** was on.

The sign-in runs on the V1 itself: GrandSlam (Apple's SRP authentication) with the anisette machine data the device provisions from its own ADI. The password lives in memory only while the flow runs, unless **Remember password** is on -- then it is written `0600` to a private device-local file, never to the card.

## The guest environment

Apple ships FairPlay only as Android libraries the MIPS player cannot run directly, so the card carries a small engine: Apple's Android libraries under `qemu` in a `.ampguest` tree on the microSD. The player manages it end to end -- with no tree on the card, the **Guest environment** row on the Apple Music settings page:

1. downloads the archive (~90 MB) over the player's own Wi-Fi, with the progress on the row;
2. checks the sha256;
3. unpacks it beside the old tree (the account's `data/` -- the ADI provisioning and the cached session -- moves aside for the swap and returns after, so an update never costs a sign-in);
4. installs the engine your firmware ships, upgrading the tree's copy whenever they differ.

The tree keeps a `data/` folder: the ADI machine provisioning and the cached session. Delete it and the next sign-in re-provisions from scratch.

## Browsing and playback

- **Search** -- the Apple catalog (songs, albums, artists, playlists) and your own library (playlists, albums, artists, songs) once signed in. The storefront follows the player's language (Japanese → `jp`, English → `us`, and so on for all eleven); there is nothing to type.
- **Full tracks** stream through the playback dispatch and the FairPlay lease; without the card's engine, tracks play the thirty-second previews.
- **Album downloads** -- the album page can download its tracks one at a time; each lands as a plain, seekable `.m4a` under `Music/Apple Music/<artist>/<album>/` with a `.tags` sidecar and artwork, so the library scan finds an ordinary track with an ordinary title and sleeve.
- **Keep on card** -- the track menu's download for the track playing now. Downloaded tracks are ordinary files: they play offline, they seek, they appear in the library like anything else on the card, and **Delete track** removes them.
- **Lyrics** -- synced and unsynced words from LRCLIB on the lyrics overlay, looked up from the stream's own metadata.

## Sound quality

Three renditions under the quality pills on the settings page:

| Pill | Stream |
|---|---|
| **AAC 256 kbps** | the catalog's default AAC rendition |
| **HE-AAC 64 kbps** | the data-saver rendition |
| **Lossless (ALAC)** | the catalog's ALAC rendition, **up to 24-bit/192 kHz Hi-Res** |

Lossless picks the ALAC rendition and falls back AAC-ward when a track has none. Hi-Res Lossless reaches the catalog's 24-bit/192 kHz masters. When the card is momentarily too full for a 192 kHz slice (a few seconds of it weighs ~12 MB), the pick settles for the 24-bit/96 kHz rendition under it rather than pressure the rest of the system. Every lossless stream (Apple's or a local FLAC) earns the now-playing badge -- **LOSSLESS**, rising to **HI-RES** above 16 bit or 48 kHz and on DSD.

## The playback lease and listening history

The official clients register every playback with the store -- the playback lease, `leaseStart` from the URL bag, with **interrupts other devices** set. The player does the same when a track starts streaming: that is the store-side registration that makes the same-account conflict pause a phone elsewhere, and it is released when the stream closes (and at shutdown, before the engine can die, so no other device is locked out).

**Send listening history to Apple** (on by default) controls whether a finished play is reported to Apple's play-activity feed, the way the official clients report plays so the song joins the account's listening history. Turn it off to keep plays private.

## Notes and limits

- Streamed tracks do not seek -- the ring has no index. **Keep on card** files are ordinary m4a files and seek normally.
- Dolby Atmos is not offered.
- The engine shares the device's RAM; when a 24/192 slice does not fit beside it at the moment, the pick steps down to 24/96 rather than pressure the rest of the system.
- The playback engine runs Android libraries under qemu at TCG speed: the first seconds of a cold start (engine boot, sign-in harvest, dispatch) take longer than a Wi-Fi round trip, and `streambridge` holds the stream's window open while that happens.
- The catalog's storefront steers what the search answers; the account's own country must match for the library tabs to fill.
