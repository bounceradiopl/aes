# Bounce Encoder 1.7.0 — narrower network exposure (design)

Approved by the owner on 18.12.2026. Base: main 035d72f (1.6.0).

## Goal

After the 1.6.0 Windows VM test the owner asked to narrow two things:
- **UDP sockets.** The receive sockets (AES67 inputs, PTP 319/320, SAP 9875) listen on 0.0.0.0 on Windows, even when an AoIP card is chosen.
- **Firewall.** The installer's firewall rule lets in any protocol from any address on every network profile.

## Decisions

1. **UDP receive sockets, Windows only.**
   - On Windows, the encoder's receive sockets bind to the AoIP card's address (`interface_ip`, or the address resolved for "automatic"), not 0.0.0.0. This covers the AES67 inputs, the PTP client (319/320) and the SAP listener (9875).
   - Packets that arrive on other cards never reach them.
   - When the AoIP card changes, the sockets are rebuilt as today.
   - On macOS and Linux, where only tests run, the bind stays 0.0.0.0. Binding a multicast receiver to a unicast address blocks multicast there.
   - Platform API, additive: `UdpSocket::open(uint16_t port, std::string* error, const std::string& local_ip = "")`. An empty `local_ip` keeps today's behaviour. POSIX ignores `local_ip` and says so in the header.
   - BounceAES Master does not change.
   - Outgoing sockets (AES67 sender, SAP announce) keep their `set_multicast_out` card choice.
2. **Panel address (TCP).**
   - A new choice in Ustawienia, „karta sieciowa Icecast”: the panel listens on the Icecast network card's address (`icecast_interface_ip`). See "Representation (ruling 1.7-R3)" below for how it is stored.
   - The panel ALWAYS also listens on 127.0.0.1, whatever `http_bind` is, so the tray icon and the local shortcut always work. With `http_bind` = 127.0.0.1 there is one listener.
   - With the choice „karta sieciowa Icecast” and the Icecast card on „automatycznie (system)”: the panel listens on 127.0.0.1 only. The panel shows a warning on save, and the log says so.
   - With the choice „karta sieciowa Icecast” and the card missing at start: 127.0.0.1 only, a Polish log line, and a retry like the Icecast streams. The panel then comes up on the card when it appears.
   - A change of the Icecast card while the choice is set moves the panel. The server has no live rebind, so the existing pattern applies: the panel shows "Nowy adres panelu … zadziała po ponownym uruchomieniu usługi" and the new address works after a service restart.
   - Defaults and migration:
     - a new config gets `http_bind_icecast` = true;
     - a file without `http_bind_icecast`: `http_bind` "0.0.0.0" with a non-empty `icecast_interface_ip` becomes `http_bind_icecast` = true;
     - "0.0.0.0" with an automatic Icecast card stays "0.0.0.0" (flag false);
     - a specific IP or 127.0.0.1 stays unchanged.
   - Export and import carry both fields. On import, the choice with a card missing on this computer follows ruling 1.5-R1: the card becomes automatic with a warning, so the panel is on 127.0.0.1 only, and the preview says so.
   - The service's fail-closed fallback (`http_bind` = 127.0.0.1 on a bad config) stays; it also sets `http_bind_icecast` = false.
   - **Representation (ruling 1.7-R3).** `http_bind` always stays an IPv4 literal, so a 1.6.0 rollback keeps the file (1.6.0 rejects a non-IPv4 `http_bind` and would discard the whole config). The choice is a new bool `http_bind_icecast` (file and API key, default true). While it is true, `http_bind` is derived: the Icecast card address, or "127.0.0.1" when the card is automatic. After a rollback 1.6.0 reads that address and the panel stays on it. A file that has the key is never migrated. A PUT of `http_bind` alone is ignored while the flag is true; the panel sends both fields. The status documents (`/api/status`, `/api/live`) carry `"panel": {port, addresses[], waiting_for?}`.
3. **Firewall (installer).** Replace the single rule "Bounce Encoder" (program, dir=in, any protocol, profile=any) with two program-scoped inbound rules for `$INSTDIR\BounceEncoder.exe`, both still profile=any (Windows often classifies AoIP networks as Public):
   - „Bounce Encoder (AoIP UDP)”: protocol=UDP, any remote address (ruling 1.7-R6: remoteip=LocalSubnet would silence sources on the same switch in another subnet, e.g. 169.254 Dante; the UDP narrowing is the Windows bind to the AoIP card);
   - „Bounce Encoder (panel TCP)”: protocol=TCP, any remote address; the panel's own bind (point 2) does the narrowing.
   - Install deletes only the old single rule; each new rule is added when missing, else its program path is updated and it is enabled (ruling 1.7-R8: a manual narrowing survives an update). Uninstall deletes all three.
4. **Version** 1.7.0, docs: ch.4 (Adres panelu, the new option, the migration), ch.2 and ch.12/15/17 firewall text, troubleshooting rows, ENCODER-TESTING new tests, README.

## Testing

- **Platform:** POSIX `open(port, err, "127.0.0.1")` still receives loopback multicast (the parameter is ignored). Windows CI and the Parallels VM: a socket bound to 127.0.0.1 receives loopback multicast; a socket bound to the AoIP card does not see a datagram sent to another local address.
- **Encoder:** the inputs, PTP and SAP pass `interface_ip` (focused tests; all on 127.0.0.1).
- **Config:** migration table, default, round trip, import rule.
- **HTTP:** with the choice and card 127.0.0.1 the panel answers on 127.0.0.1. Add a test with a second local address only where the OS has one (Linux 127.0.0.2). The always-on 127.0.0.1 listener is tested, and the automatic card gives 127.0.0.1 only.
- **Installer:** a makensis smoke test. In the VM: install, `netsh advfirewall firewall show rule name=all` shows the two rules (UDP, TCP), and the old rule is gone after an upgrade from 1.6.0.
