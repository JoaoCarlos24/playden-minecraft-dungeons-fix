# Minecraft Dungeons: Xbox sign-in fix for Playden (PS5)

Makes the Microsoft/Xbox sign-in work in **Minecraft Dungeons** (Steam app 1672970) running in
[Playden](https://github.com/leolobato/playden-ps5), and keeps it signed in across restarts.

It fixes two separate problems:

| Problem | Fix |
|---|---|
| The sign-in page never loads. The game's embedded Chromium (CEF 3.3071) starts helper programs, and a PS5 title cannot start processes. | `libcef.dll`: a small proxy in front of the real CEF that adds `--single-process` and related switches. |
| The game asks you to sign in again at every launch. Wine's Credential Manager cannot read back what it stored, because it also queries `\\.\MountPointManager`, which does not exist in Playden. | An empty file named `mountpointmanager` in the Wine prefix's `dosdevices` folder. |

## Files

- `libcef.dll`: the proxy (prebuilt). SHA-256 `c8a3bead67d66b2fc15d943b9225dbe19d6138e99d366f3e11520948e5652eb0`.
- `cef_shim_switches.txt`: the Chromium switches. You can edit it without rebuilding.
- `src/`, `build.sh`: source code and build script (MinGW-w64: `./build.sh`).

## Install

Use the "Game files" page of the Playden web UI, or FTP. Close the game first.

1. Go to `Engine/Binaries/ThirdParty/CEF3/Win64/` in the game folder.
2. Rename the original `libcef.dll` to `libcef_real.dll`. Do not delete it: the proxy loads it.
3. Copy `libcef.dll` and `cef_shim_switches.txt` from this repository into that folder.
4. In the game's Wine prefix, create an **empty** file `dosdevices/mountpointmanager` and make it
   readable and writable by the game (mode 666). On Playden the prefix is
   `<Playden data>/games/steam-1672970/library/prefixes/game/`.
5. Start the game and sign in once. From then on it signs in automatically.

Tips:
- Choose "Other ways to sign in" → password. Approving with the Authenticator app (PIN) crashes
  the game's browser.
- Keep the console clock correct. Xbox sign-in rejects a clock that is minutes off.

To undo: delete `libcef.dll` and `cef_shim_switches.txt`, rename `libcef_real.dll` back to
`libcef.dll`, and delete `dosdevices/mountpointmanager`.

## How it works

**Single-process CEF.** Every export except `cef_initialize` is forwarded to `libcef_real.dll`.
`cef_initialize` wraps the game's `cef_app_t`: when CEF asks the app to edit the browser command
line, the proxy adds the switches from `cef_shim_switches.txt` first. The proxy has no C runtime;
it logs to `cef_shim.log` next to it, and logs faults with their module and offset.

**Credential Manager.** In Wine's `dlls/advapi32/cred.c`, `CredEnumerateW`, `CredReadW`,
`CredWriteW` and `CredDeleteW` also query the host credential store through the mount manager
device. When `CreateFileW("\\.\MountPointManager")` fails with `ERROR_FILE_NOT_FOUND`, the whole
call fails, because only `ERROR_NOT_SUPPORTED` is treated as "no host store". The Xbox library
(XAL) then never finds its device key and tokens, creates a new device key at each launch, and the
saved tokens are rejected (`xsts/authorize` → 400). Wine maps `\\.\MountPointManager` to
`<prefix>/dosdevices/mountpointmanager`. If that is a regular file, `DeviceIoControl` returns
`STATUS_NOT_SUPPORTED` (`default_fd_ioctl` in `server/fd.c`) and Wine falls back to its own
registry store.

This second problem is not specific to Minecraft Dungeons: it affects any game that stores Xbox
Live credentials under Playden. In Playden it can be fixed for every game by creating that file
when a prefix is made, or by treating a failed `CreateFileW` of the mount manager as
`ERROR_NOT_SUPPORTED` in `cred.c`.

## Optional: sign in from a PC

`cef_shim_switches.txt` has a commented line `#remote-debugging-port=9222`. Uncomment it and the
proxy relays Chromium's DevTools on port 9223, so a PC on the same network can fill in the
sign-in page at `http://<PS5 IP>:9223`. Leave it off afterwards: while it is on, anyone on the
network can see the sign-in page.

---

## Português

Faz o login da Microsoft/Xbox funcionar no **Minecraft Dungeons** no Playden (PS5) e mantém o
login salvo entre aberturas do jogo.

Instalação (com o jogo fechado):

1. Na pasta do jogo, abra `Engine/Binaries/ThirdParty/CEF3/Win64/`.
2. Renomeie o `libcef.dll` original para `libcef_real.dll`. Não apague: a DLL nova usa o original.
3. Copie `libcef.dll` e `cef_shim_switches.txt` deste repositório para essa pasta.
4. No prefixo Wine do jogo (`<dados do Playden>/games/steam-1672970/library/prefixes/game/`),
   crie um arquivo **vazio** `dosdevices/mountpointmanager` com permissão 666.
5. Abra o jogo e entre na conta uma vez (pela senha: "Outras formas de entrar" → senha). Depois
   disso ele entra sozinho.

Para desfazer: apague `libcef.dll` e `cef_shim_switches.txt`, renomeie `libcef_real.dll` de volta
para `libcef.dll` e apague `dosdevices/mountpointmanager`.

## License

MIT, see `LICENSE`.
