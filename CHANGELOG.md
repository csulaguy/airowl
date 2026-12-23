# Changelog

Only hardware-tested versions (0.9, 0.10, 0.11, 0.24 with OWLCS 0.4) are in `releases/`. The earlier versions are development builds, kept in git history and tagged where noted.

## 0.24, OWLCS 0.4
Hardware-tested on the ThinkPad 755C (Warp 3 Connect): boots with the card in, OWLCS Card Services works. In `releases/`.
- Fixes the boot trap with the card in the socket (TRAP 000E, CR2 = AIROWL's data selector + 7, ESI = the offset of
  the receive buffer; 0.10's trap in direct mode was the same one). The packet filter now starts at 0, as NDIS
  requires, so nothing is indicated to a protocol until it sets a filter. 0.4-0.23 started with directed+broadcast,
  so frames went to OS/2 TCP/IP as soon as it was bound, before MPTSTART.CMD had configured it, and its
  ReceiveLookahead trapped converting the buffer address. Inserting the card after boot worked because TCP/IP had
  set its filter by then. The adapter is still open from Bind (TCP/IP never sends OpenAdapter).
- The PIT reads used for short delays are done with interrupts off, so they cannot interleave with the kernel's own
  timer reads. OWLCS 0.4 is the same fix (it shares the delay code), nothing else changed.

## 0.23, OWLCS 0.3
- OWLCS: IBM's PC Card Director (EZPLAY2.DLL) works. Card Services through the `PCMCIA$` IOCtl (category 0Dh,
  function 4Fh; 60h), clients registered that way get their events through an event semaphore (posted from a context
  hook), GetFirstClient/GetNextClient, GetClientInfo (asks the driver with CLIENT_INFO), GetFirstWindow/GetNextWindow,
  and IBM's VendorSpecific subfunctions Director uses (0,1 send an event; 0,2 a socket's resource record; 0,3 the
  resource map; 1,4/1,5 options; 2,1 next event; 3,4 socket counts). GetConfigurationInfo through the IOCtl gives the
  owner in DX, as IBM's does (Director sends CARD_REMOVAL to it to stop a card).
- AIROWL answers CLIENT_INFO, so PC Card Director shows its name for the socket.
- Director's insertion/removal beeps and sounds are its own (DosBeep / WAV files) and play on the events OWLCS
  delivers; VendorSpecific 1,4/1,5 is its slot-close password feature, kept but not acted on.

## 0.22, OWLCS 0.2
- Under Card Services the interrupt handler is hooked at INIT, as in direct mode, and Card Services is only asked
  to steer that IRQ. Hooking it from Bind (0.14-0.21) made the kernel trap at the first interrupt, on our own data
  selector (TRAP 000E at boot on a 755C whenever the card was in at boot).
- `NETADDRESS` keyword: the protocols get the address at Bind even with no card in yet, and the card is told to use
  it. Without it, a card inserted after the bind left TCP/IP with address 000000000000 (no ping); the log now says so
  and gives the line to add.
- OWLCS 0.2: an IRQ asked for by number is granted even if the client has already hooked it.

## 0.21
- If INIT fails after the timer is registered (PROTMAN refusing the registration), the timer and IRQ are
  unregistered first. Before, OS/2 unloaded the driver with its timer still registered, and the kernel later
  called freed code.

## 0.20
- Prints its own selectors at boot (data, code, the three GDT selectors), to match against kernel trap screens.
  0.19 under IBM's Card Services still traps at boot on the 755C with GDT selector 09D8 in the trap registers.

## OWLCS 0.1 (new)
- `OWLCS.SYS`: our own Card Services and Socket Services for 82365-type sockets (ThinkPad 7xx), replacing IBM's
  `PCMCIA.SYS` + `IBM2SS01.SYS`. Same device name and calling convention, so AIROWL and IBM's clients work
  unchanged. `CSSTAT.EXE` shows sockets, resources, clients and the log. See `cs/README.TXT`.
- `emu/csemu.py`: OWLCS on a fake two-socket 755C, alone and with AIROWL talking to it.

## 0.19
- Calls into Card Services save and restore FS, GS and all 32-bit registers. IBM's PCMCIA.SYS uses 32-bit
  registers; 0.18 handed whatever it left in them back to the caller of Bind, and the kernel trapped at boot
  (the same kind of trap as 0.10's).
- Under Card Services, IRQs are requested one at a time in `INTERRUPT` order. Given the whole list as one mask,
  IBM's Card Services took the lowest.

## 0.18
- After configuring a window, the driver waits up to 2.5 s for the card's firmware to answer, not 0.1 s. Under IBM's
  Card Services the card is powered up when the configuration is requested, so 0.14-0.17 never waited long enough.
  The same applies in direct mode, where the first window (140h) used to "fail" for the same reason.
- When the card doesn't answer, the log shows the probe result and the card's registers.

## 0.17
- Under Card Services, a window where the card doesn't answer is given back and the next one from `IOBASE` is tried,
  as in direct mode. On a 755C the card never answers at 140h; 0.16 gave up there.

## 0.16
- IBM's Card Services returns tuple data with the tuple's code and link bytes in front, so 0.14/0.15 read the
  Aironet's manufacturer ID as 0420/015F and left the card alone. When the first byte is the tuple code, the
  tuple is read again from offset 2, as 3Com's ELPC3 does.

## 0.15
- The verbose log records every Card Services call with its status, and every Card Services event.

## 0.14 (not yet hardware-tested)
- **Card Services client.** With IBM's `PCMCIA.SYS` loaded, AIROWL registers with Card Services when the protocols bind
  and gets its I/O window, IRQ and configuration from it instead of programming the socket controller. Card removal,
  reinsertion (same I/O and IRQ), insertion after boot (polled) and suspend/resume are handled. Without Card Services,
  or with `CARDSERVICES = "NO"`, it works as before.
- The channel is shown only when the card reports one. The configuration's channel field is only the ad-hoc channel
  (it said 1 against an AP on 11).
- AIROSTAT says whether the socket is handled by Card Services and whether a card is present.

## 0.13
- Logs the card's stored antenna setting and uses both antennas (diversity). `ANTENNA` keyword.

## 0.12
- Allows every rate the card supports (whatever set was stored on the card is replaced). `RATES` keyword. 5.5 Mb/s
  shown correctly. AIROSTAT lists the allowed rates.

## 0.11 (2026-12-23): tag `v0.11`
- Built as 286 code, so the driver never touches FS or GS. The entry points also save FS, GS and the full 32-bit
  registers. 0.10 trapped the kernel (TRAP 000E, CR2 = a selector value) on a 755C once IBM's LAN requester
  (NETWKSTA.200) loaded; 0.11 boots with it.

## 0.10 (2026-12-23): tag `v0.10`
- The boot-time association message shows the real channel (from the actual configuration) and the signal (through the
  card's RSSI table) instead of the raw status fields. Works on a ThinkPad 755C under OS/2 Warp 3 Connect.

## 0.9 (2026-12-23): first version working on hardware (tag `v0.9`)
- Any non-zero NDIS buffer pointer type is a virtual pointer, as in IBM's CISCOPCM. OS/2 TCP/IP's buffers had been mapped
  as physical addresses, so every frame sent was garbage of the right length. Ping and internet now work on a ThinkPad 755CX.
- The log records the transmit descriptors (immediate length, block types and lengths).

## 0.8
- Accepts `DriverName = AIROWL` as well as `AIROWL$`.

## 0.7
- Card interrupts are enabled only after INIT has finished. The logger never writes to the screen from interrupt context.
  0.6 trapped (DosWrite from the IRQ handler during the `LINKWAIT`/`PAUSE` wait at boot).

## 0.6
- The packet trace includes a hex dump (transmitted frames, and received frames addressed to us, ARP and DHCP). The log is now 8 KB.

## 0.5
- Transmit failures reported by the card are counted and logged with the card's status word. Packet trace and a
  filtered-frame counter added.
- AIROTEST `/ARP=ip /MYIP=ip`.

## 0.4
- The adapter is open from Bind, and the default filter is directed + broadcast. Received frames had been dropped if the
  protocol never sent OpenAdapter.
- The real channel is read from the actual configuration (the status record says 0 in infrastructure mode). Signal now comes
  through the card's RSSI table, with noise and SNR shown.
- `TXPOWER` is checked against the levels the card offers.

## 0.3
- INIT maps attribute memory with PhysToUVirt. INIT runs at ring 3, where the GDT selectors trapped (c0000005).

## 0.2
- `VERBOSE` / `AIROWLV.OS2`, `LINKWAIT`.
- `IOBASE`, `INTERRUPT` and `MEMWINDOW` lists and `AUTO`, with live tests: busy ports are skipped, and an IRQ must deliver a test
  interrupt. If no IRQ works, the driver falls back to polled mode.

## 0.1
- First build: socket setup without Card Services, IRQ or polled, WEP, NDIS 2.0.1 MAC, AIROTEST, AIROSTAT, emulator harness.
