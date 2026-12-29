# Ampwit Server

Your own music server for the [Ampwit](https://do1ob.com/apps/music-player) player. Keep the music at home or on a VPS, free up your phone, save what you choose for offline listening. No accounts, no cloud, nothing is sent anywhere.

> **Early development.** The library, access and file streaming work. The web page for uploads and the connection screen in the app are not ready yet.

## Run

```sh
docker compose up -d
docker compose logs ampwit    # prints the owner link and a QR code
```

or without Docker (Go 1.27+):

```sh
go build -o ampwit-server . && ./ampwit-server
```

Open the printed link once: you are the owner. It works for 24 hours; `ampwit-server -link` prints a new one.

| Flag | Variable | |
| :-- | :-- | :-- |
| `-data` | `AMPWIT_DATA` | database and covers, default `data` |
| `-music` | `AMPWIT_MUSIC` | music folder, default `<data>/music` |
| `-extra` | `AMPWIT_EXTRA` | an existing collection, **never changed**; several are separated like `PATH` |
| `-url` | `AMPWIT_URL` | address from outside, `https://` only |
| `-listen` | `AMPWIT_LISTEN` | default `:8484` |
| `-name` | `AMPWIT_NAME` | name shown in the app |

A 64-bit system (amd64 or arm64) is recommended: elsewhere the codecs run without a compiler and are much slower.

With Docker, set `AMPWIT_URL` or open the page by the computer's address (`http://192.168.x.x:8484`), not `localhost`: a container does not know the address your phone can reach. Automatic discovery in the network needs `network_mode: host` (Linux).

## How access works

- A link is `<address>/#<key>`. The part after `#` never reaches proxy logs. It lives for a day and is exchanged for a key of that one device, which you can revoke.
- Apps never send their key again, they **sign** requests with it: `Authorization: Ampwit <device>:<expires>:<signature>`, where the signature is base64url of HMAC-SHA-256 over `METHOD\npath?query\nexpires\nhex(sha256(body))`. Whoever listens on your Wi-Fi gets one file for a while, not the server.
- Without a link a phone can ask; the owner allows it after comparing four digits.
- Roles: `listen`, `add`, `owner`.

## Your files

Plain folders. Moved and renamed files keep their place in playlists, playlists are mirrored to `Playlists/*.m3u8`, and an unmounted disk is not taken for a deleted collection.

## Development

`go test -race ./...`

Audio is read by Ampwit's own codecs, compiled to WebAssembly and run in a sandbox that sees one file at a time. Their source is in [codecs/src](codecs/src); `codecs/build.sh` downloads the few libraries they use (checked by SHA-256) and rebuilds `internal/codecs/codecs.wasm`.

## Licence

Apache-2.0, see [LICENSE](LICENSE). Third-party parts keep their own permissive licences: [codecs/LICENSES.md](codecs/LICENSES.md).
