# gsm2sip

`gsm2sip` bridges cellular modems and SIP using `libre` + `libbaresip`, supporting bidirectional voice calls (including DTMF) and SMS forwarding.

## Quick start with a SIP client

From the project directory, run the gateway alongside a SIP client on the same machine. The client listens for direct SIP traffic on UDP port 5060. This command uses the dummy modem and ALSA's `null` device so you can test without a modem, speakers, or a microphone. See [Build](#build) if you still need the executable.

```bash
./build/gsm2sip --modem-backend dummy \
  --audio-backend alsa --audio-in null --audio-out null \
  --sip-listen 127.0.0.1:5062 --sip-peer sip:client@127.0.0.1:5060
```

From the SIP client, call or send a SIP MESSAGE to `sip:+12025550100@127.0.0.1:5062`. The dummy modem answers after a short delay, plays `tests/voice.wav` into the SIP audio stream once connected, and prints received messages to the console. Set `--sip-peer` to your client's SIP URI to receive simulated calls and texts. See [Test without a modem](#test-without-a-modem) for the simulator commands.

## Register a SIP phone

With ModemManager modem `0` and the default PulseAudio devices, these two options enable password-based registration. Replace the example password before running the command.

```bash
./build/gsm2sip --sip-account desk --sip-account-password 'replace-with-a-strong-password'
```

On the phone, set the registrar or server to the gateway's LAN address and SIP port (5060 by default). Select UDP, enter `desk` as both the SIP username and authentication username, and use the configured password. On a fresh password-based registration, the registrar sends a `401 Unauthorized` Digest challenge with the server nonce. Baresip automatically sends an authenticated `REGISTER` to finish registration. Dial the cellular number as you would a SIP extension.

With a local account enabled, new calls and SMS to the GSM modem must come from a registered device's UDP address and port. Devices can share the account. Incoming GSM calls and SMS go to the most recently registered or refreshed device when `sip_peer` is unset. An explicit `sip_peer` takes priority.

When routing by registration and no phone is registered, the gateway lets an incoming GSM call keep ringing. As soon as a phone registers, the gateway forwards the call if it is still in progress, subject to the caller ID settings. If the call has ended and SMS support is enabled, the gateway puts a missed-call notification in the same in-memory queue as incoming SMS. The notification includes the UTC time when the gateway first detected the call. The gateway delivers the queued items in order as SIP `MESSAGE` requests after registration, using the configured caller ID settings.

A phone can lose network access while its UDP registration is still valid. If the phone gives no SIP response to an incoming call within five seconds, the gateway skips that contact until it registers again. It tries another reachable contact if one is available. If the caller hangs up before the gateway receives any SIP response, the gateway queues a missed-call notification even when the caller hangs up within the five-second window.

For a phone with a trusted fixed IP address, supply `--sip-account-ip` with the username and leave the password empty. Keep **Register** enabled on the phone and leave both authentication fields blank. If both a password and IP are configured, registration requires both checks. See [Configuration file](#configuration-file) for the equivalent file settings.

## Features

- **Modem Control**:
  - **Primary**: `ModemManager` (`libmm-glib` over system D-Bus) — supports Voice (`CallAdded`, `CallDeleted`, `StateChanged`, `DtmfReceived`, `CreateCall`, `Start`, `Accept`, `Hangup`, `SendDtmf`) and Messaging (`Added`, `List`, `Create`, `Send`, `Delete`), plus dynamic interface hotplug (`interface-added`).
  - **Fallback**: Direct POSIX `termios` AT serial port (`--modem-backend auto` with `--serial-port`, or `--modem-backend serial`) — supports `ATD`, `ATA`, `AT+CHUP`/`ATH`, `AT+CLCC` state polling, `RING`/`+CLIP`, and `AT+VTS` DTMF. SMS reception uses PDU mode (`AT+CMGF=0`) where supported. Sending uses text mode with `UCS2`, `UTF-8`, or `GSM`.
- **Audio Interface & Channel Routing**:
  - The in-process `baresip` driver supports `pulse` (PulseAudio or PipeWire's PulseAudio server) and `alsa`. These backends support device name or substring matching and channel selection for input and output.
  - The `pulse` backend prefers non-monitor capture sources and accepts monitor sources by explicit name. The `all` setting mixes capture channels and duplicates playback to the opened channels.
  - The native `pipewire` backend uses the baresip PipeWire module. Use PipeWire node names and configure channel routing in the PipeWire graph. `--test-audio` uses the PulseAudio-compatible server for this backend.
- **SIP Signaling & Media**:
  - Built on `libre` and `libbaresip` (`g711.so`, `l16.so`, `auconv.so`, `auresamp.so`, `in_band_dtmf.so`).
  - Supports IPv4 and IPv6 for SIP signaling and RTP audio, with dual-stack SIP listening by default.
  - Supports both P2P (`sip_regint = 0`) and SIP registrar/PBX deployments.
  - SIP phones and softphones can register directly with `gsm2sip` over UDP.
  - Flexible SIP-to-GSM SMS addressing via `X-GSM-To` header, Request-URI / `To` user part, or body prefix (`@number msg`, `to:number msg`, `number: msg`).
  - Incoming multipart SMS are reassembled before forwarding as one SIP MESSAGE. The serial backend uses TP-UDHI and supports both 8-bit and 16-bit concatenation references for GSM-7 and UCS2 text. Reassembly on serial modems requires PDU mode. ModemManager assembles multipart SMS itself.
  - Optional deletion of stored incoming SMS after the SIP peer returns a successful final response, including all stored parts of a reassembled SMS.
  - By default, forwarding requires the GSM caller or sender number and uses `sip:<PhoneNumber>@<Hostname>` in the SIP `From` header. The [SIP settings](#sip) control caller ID waiting and the forwarding identity.

## Build

```bash
cmake -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure
python3 tests/test_integration.py --simulator-only build/gsm2sip
```

### Modular build & compile-time trimming

The project is split into library-isolated CMake modules (`src/common`, `src/audio`, `src/modem`, `src/sip`, `src/bridge`, `src/diag`) so optional backends, external libraries, and service features can be trimmed at compile time (all `ON` by default):

| CMake option | Default | Controls & external dependencies |
| --- | --- | --- |
| `GSM2SIP_ENABLE_MODEM_MM` | `ON` | ModemManager D-Bus backend (`ModemManager`, `mm-glib`, `glib-2.0`, `gio-2.0`) |
| `GSM2SIP_ENABLE_MODEM_SERIAL` | `ON` | Direct POSIX AT serial port backend |
| `GSM2SIP_ENABLE_MODEM_DUMMY` | `ON` | Dummy simulator modem and WAV voice playback |
| `GSM2SIP_ENABLE_AUDIO_PULSE` | `ON` | PulseAudio / PipeWire-PA audio backend (`libpulse`, `libpulse-simple`) |
| `GSM2SIP_ENABLE_AUDIO_ALSA` | `ON` | ALSA audio backend (`alsa`) |
| `GSM2SIP_ENABLE_AUDIO_PIPEWIRE` | `ON` | Native PipeWire audio backend (runtime baresip `pipewire.so`) |
| `GSM2SIP_ENABLE_VOICE` | `ON` | Bidirectional voice call and DTMF bridging |
| `GSM2SIP_ENABLE_SMS` | `ON` | Bidirectional SMS forwarding (SIP MESSAGE, PDU/multipart) |
| `GSM2SIP_ENABLE_SIP_REGISTRAR` | `ON` | Built-in local UDP SIP registrar (`--sip-account*`) |
| `GSM2SIP_ENABLE_CALLER_ID_REFRESH` | `ON` | Mid-dialog SIP caller ID refresh (`UPDATE` / `re-INVITE`) |
| `GSM2SIP_ENABLE_DIAGNOSTICS` | `ON` | `--probe-modem` and, when ALSA or PulseAudio is enabled, `--list-audio` and `--test-audio` |

At least one of `GSM2SIP_ENABLE_VOICE` or `GSM2SIP_ENABLE_SMS`, at least one modem backend, and (when voice is enabled) at least one audio backend must remain `ON`.

The default modem selection is `auto` when ModemManager is enabled. Otherwise it uses `serial` when available and `dummy` when that is the only backend. A native PipeWire self-test uses PipeWire's PulseAudio-compatible server and requires the PulseAudio backend.

Example trimmed builds:

```bash
# Serial + ALSA voice/SMS gateway (no GLib/ModemManager, PulseAudio, registrar, or diagnostics)
cmake -B build -G Ninja \
  -DGSM2SIP_ENABLE_MODEM_MM=OFF -DGSM2SIP_ENABLE_MODEM_DUMMY=OFF \
  -DGSM2SIP_ENABLE_AUDIO_PULSE=OFF -DGSM2SIP_ENABLE_AUDIO_PIPEWIRE=OFF \
  -DGSM2SIP_ENABLE_SIP_REGISTRAR=OFF -DGSM2SIP_ENABLE_DIAGNOSTICS=OFF \
  -DGSM2SIP_ENABLE_CALLER_ID_REFRESH=OFF

# Minimal SMS-only serial gateway (no audio libraries, no GLib)
cmake -B build -G Ninja \
  -DGSM2SIP_ENABLE_VOICE=OFF -DGSM2SIP_ENABLE_MODEM_MM=OFF \
  -DGSM2SIP_ENABLE_MODEM_DUMMY=OFF -DGSM2SIP_ENABLE_SIP_REGISTRAR=OFF \
  -DGSM2SIP_ENABLE_DIAGNOSTICS=OFF
```

## Diagnostics & Usage

### Communication logs

The default `info` level writes timestamped communication activity to standard error. It includes incoming and outgoing calls, answers and hang-ups with the cellular number when available, SMS text and sender or recipient numbers, SIP registration and refresh events, and signaling failures. SMS entries keep Unicode text readable and escape line breaks and control characters so each entry occupies one line.

Local UDP phones are reported as unregistered when they remove their registration, or as expired when they stop renewing it. Upstream registration failures and SIP call transport errors include the reported reason. UDP peer loss becomes visible when a transaction fails or a registration expires.

Use `--log-level warn` or `log_level = warn` in the configuration file to suppress routine activity and SMS content. To retain the default output in a file, append `2>>gsm2sip.log` to the gateway command.

### Check the modem and audio

```bash
# List PulseAudio/PipeWire and ALSA devices
./build/gsm2sip --list-audio

# List ModemManager devices, then probe the selected modem
mmcli -L
./build/gsm2sip --probe-modem --modem-backend mm --modem 0

# Test audio capture and playback with channel routing
./build/gsm2sip --test-audio \
  --audio-in "ClearChat Pro USB" --audio-in-channel 0 \
  --audio-out "ClearChat Pro USB" --audio-out-channel left
```

Replace `0` with the index shown by `mmcli -L` and use device names from `--list-audio`.

### Run with a fixed SIP peer

This example uses ModemManager with a serial fallback and forwards incoming calls and SMS to `sip:client@192.168.1.50:5060`.

```bash
./build/gsm2sip \
  --modem-backend auto --modem 0 --serial-port /dev/ttyUSB1 \
  --audio-in "ClearChat Pro USB" --audio-out "ClearChat Pro USB" \
  --audio-in-channel 0 --audio-out-channel left \
  --sip-listen '[::]:5060' --sip-peer sip:client@192.168.1.50:5060
```

### Use dual-stack or IPv6 for SIP

The default `sip_listen = [::]:5060` serves IPv4 and IPv6 over UDP and TCP on the same port, including available loopback addresses. `0.0.0.0:5060` also selects both address families. On systems with one family available, the gateway listens on that family. Use `--sip-listen '[::]:5060'` on the command line or choose a different port.

Put IPv6 literals in square brackets in `sip_listen` and in SIP URIs such as `sip_aor`, `sip_peer`, and `sip_outbound`. This example uses an IPv6 SIP client on the same machine.

```ini
[sip]
sip_listen = [::1]:5062
sip_aor = sip:gsm2sip@[::1]:5062
sip_peer = sip:client@[::1]:5060
```

Specify the gateway's IPv6 address to bind a single interface address. The CLI equivalents are `--sip-listen`, `--sip-aor`, and `--sip-peer`.

For a phone that registers with the gateway, `sip_account_ip` takes a bare address such as `2001:db8::20`. The optional `sip_from_host` accepts an IPv6 literal with or without brackets and formats it for the SIP `From` URI.

### Test without a modem

Use `--modem-backend dummy` or set `modem_backend = dummy` in your configuration. The [quick start](#quick-start-with-a-sip-client) shows the command for a client on the same machine.

For a baresip phone that registers over UDP, use the gateway's LAN IP and the phone's source IP. This example allows passwordless registration for `sip:10000@192.168.1.20` from `192.168.1.50`.

```bash
./build/gsm2sip --modem-backend dummy \
  --audio-backend alsa --audio-in null --audio-out null \
  --sip-listen 192.168.1.20:5060 --sip-aor sip:gsm2sip@192.168.1.20 \
  --sip-from-host 192.168.1.20 --sip-account 10000 --sip-account-ip 192.168.1.50
```

Keep **Register** enabled in baresip with both authentication fields blank. After starting or restarting the gateway, wait for a `registered SIP account` log entry before testing. If a fixed `--sip-peer` such as `sip:10000@192.168.1.50:5060` returns `404 Not Found`, remove that option and refresh the phone's registration. Baresip can use a generated username in its Contact URI, which the gateway learns from REGISTER.

To simulate an incoming cellular call or SMS, type these commands into the gateway's terminal.

```text
call +12025550100
hangup
sms +12025550100 Hello from the dummy modem
```

Wait for the client to ring or answer before typing `hangup`. Calls and texts in this mode are simulated. The same commands can be supplied through a pipe on standard input.

## Configuration file

Copy the example to `gsm2sip.conf` and adjust its sample hardware and fixed peer settings for your installation. [Example configuration](gsm2sip.conf.example)

```bash
cp gsm2sip.conf.example gsm2sip.conf
# Edit gsm2sip.conf, then start the gateway.
./build/gsm2sip --config gsm2sip.conf
```

To use a registered phone for incoming calls and SMS, comment out the example's `sip_peer` and add a local account.

```ini
[sip]
sip_account = desk
sip_account_password = "replace-with-a-strong-password"
```

### Startup options and precedence

1. Startup begins with the built-in defaults below. To load a file, including one named `gsm2sip.conf`, pass `-c FILE` or `--config FILE`. If you supply the option more than once, the last path is used.
2. The selected file loads before command-line overrides, regardless of where `--config` appears. For example, `./build/gsm2sip --log-level debug -c gsm2sip.conf` uses `debug` even if the file sets a different level. Repeated command-line settings take their last value.
3. After both passes, a local account requires a nonempty `sip_account` and at least one nonempty `sip_account_password` or `sip_account_ip`. Leave all three empty to disable local accounts. Account names may contain ASCII letters, digits, and `_.+-`. Validation also applies to diagnostic commands.

`-h` or `--help` prints the option list and exits with status 0 before loading a file. Otherwise, the gateway runs by default. `--list-audio`, `--test-audio`, and `--probe-modem` run a diagnostic and exit. If you specify more than one, the last one selects the action. Configuration errors, unrecognized options, missing option values, and unexpected positional arguments exit with status 2. A failed diagnostic or gateway startup exits with status 1.

### File syntax

- Write one `key = value` per line. Keys are case-insensitive, and whitespace around the key and value is trimmed. Later assignments to the same setting override earlier ones.
- Blank lines and lines starting with `#`, `;`, or `[` after whitespace are skipped. Headings such as `[sip]` are optional labels. All keys have file-wide scope.
- Use `#` for inline comments. A semicolon within an unquoted value stays part of the value, as in `sip_outbound = sip:pbx.example.com;transport=udp`.
- Single or double quotes preserve literal `#` characters and spaces inside the value. A quoted value can be followed by whitespace and a `#` comment, as in `sip_account_password = "demo#password" # Example`. Backslashes are literal. For `sip_aor`, a quoted display name followed by an angle-bracketed URI is also accepted, as in `sip_aor = "Desk Gateway" <sip:gsm2sip@example.com>`.
- Boolean values are case-insensitive and accept `true`, `yes`, `on`, or `1` for true, and `false`, `no`, `off`, or `0` for false. Numeric settings for baud rate, sample rate, registration interval, and caller ID timeout accept decimal integers from `0` through `4294967295`. The baud rate must be greater than zero.
- A well-formed assignment to an unknown key produces a warning and is ignored. An unreadable file, a line missing `=`, a malformed quoted value, or a value rejected by the parser stops startup before command-line overrides are applied. The configured log level takes effect after parsing.

The tables list the built-in defaults. Switches such as `--no-auto-enable` and `--delete-sms` take no value and set the corresponding boolean in the direction indicated by the switch. File keys accept either boolean value.

### Modem

| File key | CLI option | Built-in default | Meaning |
| --- | --- | --- | --- |
| `modem_backend` | `--modem-backend TYPE` | `auto` | `auto` tries ModemManager first and falls back to a configured serial port. Other choices are `mm` (`modemmanager`), `serial` (`at`), and `dummy`. |
| `modem_id` or `modem` | `--modem ID` | `0` | ModemManager index, full D-Bus path, IMEI, or `any`. |
| `modem_auto_enable` | `--no-auto-enable` | `true` | Automatically enable a disabled ModemManager modem. |
| `serial_port` | `--serial-port DEV` | Empty | AT serial device for the serial backend or auto fallback. |
| `serial_baud` | `--serial-baud RATE` | `115200` | Serial baud rate. |
| `serial_init_cmd` | `--serial-init-cmd CMD` | Empty | Extra AT command run after serial initialization. |
| `delete_forwarded_sms` | `--delete-sms` | `false` | Delete stored incoming SMS after the SIP peer accepts the message. |

### Audio

| File key | CLI option | Built-in default | Meaning |
| --- | --- | --- | --- |
| `audio_backend` | `--audio-backend TYPE` | `pulse` | `pulse` (`pulseaudio`), `alsa`, or `pipewire` (`pw`). |
| `audio_in` | `--audio-in DEV` | `default` | Capture device name or substring, or a PipeWire node name. |
| `audio_out` | `--audio-out DEV` | `default` | Playback device name or substring, or a PipeWire node name. |
| `audio_in_channel` | `--audio-in-channel CH` | `all` | PulseAudio or ALSA capture channel. |
| `audio_out_channel` | `--audio-out-channel CH` | `all` | PulseAudio or ALSA playback channel. |
| `audio_srate` | `--audio-srate HZ` | `0` | Audio sample rate override in Hz. `0` follows the negotiated SIP codec rate. |

Channel selectors accept `all`, `mix`, or `-1` to mix capture channels or duplicate playback. Use `left` or `l` for channel 0, `right` or `r` for channel 1, or an index from 0 through 31. Configure native PipeWire channel routing in the PipeWire graph.

### SIP

| File key | CLI option | Built-in default | Meaning |
| --- | --- | --- | --- |
| `sip_listen` | `--sip-listen ADDR:PORT` | `[::]:5060` | Local SIP bind address and port. |
| `sip_aor` | `--sip-aor URI` | `sip:gsm2sip@localhost` | Gateway's SIP address of record. |
| `sip_auth_user` | `--sip-auth-user USER` | Empty | Username for upstream SIP registration. |
| `sip_auth_pass` | `--sip-auth-pass PASS` | Empty | Password for upstream SIP registration. |
| `sip_outbound` | `--sip-outbound URI` | Empty | SIP registrar or outbound proxy URI. |
| `sip_regint` | `--sip-regint SEC` | `0` | Upstream registration interval in seconds. `0` disables upstream registration. |
| `sip_account` | `--sip-account USER` | Empty | Local username for phones that register with the gateway over UDP. |
| `sip_account_password` | `--sip-account-password PASS` | Empty | Local account password. |
| `sip_account_ip` | `--sip-account-ip IP` | Empty | Restrict registration to a bare IPv4 or IPv6 address. An IP alone can authenticate the account. |
| `sip_peer` | `--sip-peer URI` | Empty | Fixed destination for incoming GSM calls and SMS, taking priority over a registered phone. |
| `sip_catchall` | `--sip-no-catchall` | `true` | Accept SIP requests for any dialed user. |
| `sip_from_caller` | `--sip-from-caller VALUE` | `auto` | Accepts `auto` or a boolean value. With caller ID waiting disabled, `false` uses the gateway's SIP AOR for forwarding. |
| `sip_from_host` | `--sip-from-host HOST` | Empty | Hostname or IP for forwarded SIP `From` URIs. |
| `wait_caller_id` | `--wait-caller-id` / `--no-wait-caller-id` | `true` | Require the GSM caller or sender number before forwarding. |
| `wait_caller_id_timeout` | `--wait-caller-id-timeout MS` | `5000` | Wait time in milliseconds. `0` disables the call timer and uses a 5000 ms wait for ModemManager SMS sender polling. |
| `sip_codecs` | `--sip-codecs LIST` | `PCMU/8000/1,PCMA/8000/1` | Comma-separated baresip audio codec list. |
| `sip_module_path` | `--sip-module-path DIR` | Auto-detected | Directory containing the baresip modules. |
| `sms_prefix_sender` | `--no-sms-prefix` | `true` | Prefix forwarded SMS text with the sender number in brackets when available. |
| `early_media` | `--early-media` | `false` | Send `183 Session Progress` with early media after the initial `180 Ringing`. |

With caller ID waiting enabled, the gateway logs an error and skips forwarding if it cannot obtain the number. Disabling the wait lets calls and SMS start with the gateway's SIP AOR when the number is unavailable. For a call, the gateway can refresh the identity using `UPDATE` or a re-INVITE when the number arrives. When the GSM number is used in `From`, the host defaults to the connected modem's IMEI or `dummy` for the simulator, then falls back to the SIP AOR host if needed.

For `sip_module_path`, startup selects the first readable and searchable directory in this order, with `/usr/lib64/baresip/modules` as the fallback.

1. `/usr/lib64/baresip/modules`
2. `/usr/lib/baresip/modules`
3. `/usr/local/lib/baresip/modules`
4. `/usr/local/lib64/baresip/modules`

### General

| File key | CLI option | Built-in default | Meaning |
| --- | --- | --- | --- |
| `log_level` | `--log-level LEVEL` | `info` | `error` (`err`), `warn` (`warning`), `info`, or `debug` (`dbg`). |
