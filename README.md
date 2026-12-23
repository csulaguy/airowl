<p align="center"><img src="art/airowl-banner.png" alt="AIROWL" width="800"></p>

# AIROWL

An NDIS 2.0.1 driver for the **Cisco Aironet 340/350 PC Card** under **OS/2** (Warp 3, Warp 4, and MPTS).

IBM's own driver (CISCOPCM.OS2 0.91) needs Card Services and TIMER0.SYS, doesn't do WEP, and on a ThinkPad 755
it mostly doesn't work. AIROWL replaces it.

- **Card Services or none.** With IBM's `PCMCIA.SYS` loaded it is a normal Card Services client, so other PC Cards keep
  working, and it copes with the card being pulled and put back and with suspend/resume. Without it, it sets up the
  socket itself through the Intel 82365-compatible controller at 3E0h (as in the ThinkPad 7xx).
- **IRQ or polled.** Polled mode runs off the system timer through DevHlp SetTimer, so **no TIMER0.SYS**. In IRQ mode the
  timer also picks up any interrupt that got lost.
- **Finds its own resources.** `IOBASE` and `INTERRUPT` take a list or `AUTO`. A window is skipped if anything already
  answers there. An IRQ is skipped if another driver owns it or another device is already raising it. An IRQ is used
  only if a test interrupt from the card actually arrives on it. If no IRQ works, the driver falls back to polled mode.
- **WEP** 40/104-bit keys, SSID, ad-hoc, channel and transmit power from PROTOCOL.INI. The card does the encryption.
- **Verbose boot** (`AIROWLV.OS2` or `VERBOSE = "YES"`). It prints socket registers, every CIS tuple, each I/O and IRQ it tried and
  why, the card's capabilities and stored settings, and can wait for association and print the AP, channel and signal.
- **AIROSTAT.EXE** shows link, AP, channel, signal/noise in dBm, counters, transmit failures reported by the card, and
  the driver's log with a packet trace (`AIROSTAT /LOG`).
- **AIROTEST.EXE** (DOS) brings the card up and associates without any driver. `/ARP=` sends ARP requests through
  the same card code (this mode isn't hardware-tested yet).

## Status

**Works on real hardware:** ThinkPad 755CX (OS/2 with MPTS) since 0.9, and ThinkPad 755C on OS/2 Warp 3 Connect with 0.10. 0.11 also runs alongside IBM's LAN requester (NETWKSTA.200), which trapped the kernel with 0.10. 0.24 boots with the card in the socket every time and runs under Card Services, both with OWLCS (our own Card Services, included) and alongside IBM's PC Card Director.
The card was an AIR-PCM352 (firmware 5.41) on a Cisco access point, IRQ 15 at I/O 280h on the 755CX, with DHCP/static IP,
ping and internet working.

| | |
|---|---|
| Works | INIT, PROTMAN registration, binding (TCP/IP), transmit, receive, IRQ and polled modes, WEP setup, status IOCtl |
| New in 0.14, not yet hardware-tested | Card Services client mode (`PCMCIA.SYS` loaded): coexistence with other PC Cards, hot swap, suspend/resume |
| Not yet | WPA (the card can't) |

## Download

From [releases/](releases/) (hardware-tested builds only):

| file | what |
|---|---|
| [`airowl-0.24.img`](https://github.com/csulaguy/airowl/raw/main/releases/airowl-0.24.img) (**latest**) | 1.44 MB diskette image with everything below (AIROWL 0.24 + OWLCS 0.4) |
| [`airowl-0.24.zip`](https://github.com/csulaguy/airowl/raw/main/releases/airowl-0.24.zip) | the same files in a zip |
| [`0.24/`](releases/0.24/) | the plain files |
| [`airowl-0.11.img`](https://github.com/csulaguy/airowl/raw/main/releases/airowl-0.11.img), [`0.11/`](releases/0.11/), [`airowl-0.10.img`](https://github.com/csulaguy/airowl/raw/main/releases/airowl-0.10.img), [`0.10/`](releases/0.10/), [`airowl-0.9.img`](https://github.com/csulaguy/airowl/raw/main/releases/airowl-0.9.img), [`0.9/`](releases/0.9/) | older releases |

Checksums are in [`releases/SHA256SUMS`](releases/SHA256SUMS). Write the image with `dd` or
[RawWrite for Windows](https://www.chrysocome.net/rawwrite).

## Install

1. Copy `AIROWL.OS2` (or the verbose `AIROWLV.OS2`) and `AIROWL.NIF` to `C:\IBMCOM\MACS`, and `AIROSTAT.EXE` somewhere on the PATH.
2. In `CONFIG.SYS`, after `DEVICE=C:\IBMCOM\PROTMAN.OS2`, add:
   ```
   DEVICE=C:\IBMCOM\MACS\AIROWL.OS2
   ```
   Remove CISCOPCM.OS2 and TIMER0.SYS, and any Cisco entry in `AUTODRV2.INI`. IBM's PC Card stack (`PCMCIA.SYS`, the
   `IBM?SS??.SYS` socket services) can stay: AIROWL then gets the card through Card Services when the protocols bind.
3. In `C:\IBMCOM\PROTOCOL.INI`, add a section and point your protocols' `Bindings =` at it:
   ```
   [AIROWL_nif]
      DriverName = AIROWL$
      IOBASE = 0x280
      INTERRUPT = 15
      SSID = "yournet"
   ;  WEPKEY1 = "0123456789"

   [tcpip_nif]
      DriverName = TCPIP
      Bindings = AIROWL_nif
   ```
4. Set TCP/IP up as usual: `dhcpstrt -i lan0`, or `ifconfig lan0 ...` plus `route add default ...` in `SETUP.CMD`.

### PROTOCOL.INI keywords

| keyword | |
|---|---|
| `IOBASE` | 64-byte I/O window: one value, a list (`0x140, 0x280`) or `AUTO`. On a 755CX avoid 0x180 (fast IR at 1A0h) and 0x300 (Mwave MIDI at 330h) |
| `INTERRUPT` | IRQ, a list (`15, 3, 0`) or `AUTO`. `0` = polled |
| `SOCKET` | 0-3, default: first socket with a card in it |
| `MEMWINDOW` | free 4 KB for reading the CIS during setup, default `0xD000`, list or `AUTO` |
| `SSID` | network name. Leave it out to keep the one stored on the card |
| `WEPKEY1`-`WEPKEY4` | 10 or 26 hex digits |
| `TXKEY` | key used to transmit, 1-4 |
| `AUTH` | `"OPEN"` or `"SHARED"` |
| `ADHOC`, `CHANNEL` | `"YES"` and 1-14 for ad-hoc |
| `TXPOWER` | mW, one of the levels the card offers (350: 1 5 20 30 50 100) |
| `ANTENNA` | `"BOTH"` (default: diversity, the card picks the better antenna per packet), `"RIGHT"` or `"LEFT"`. The setting stored on the card is replaced |
| `CARDSERVICES` | `"NO"` sets the socket up directly even when `PCMCIA.SYS` is loaded |
| `RATES` | Mb/s the card may use, `"1,2,5.5,11"`, or one value for a fixed rate. Default: every rate the card supports (whatever is stored on the card is replaced) |
| `WEPSAVE` | `"YES"` also stores the keys in the card's flash |
| `VERBOSE` | `"YES"`, or `"PAUSE"` to hold the screen 10 s after loading |
| `LINKWAIT` | seconds to wait at boot for association and report it |

## Building

[Open Watcom 2](https://github.com/open-watcom/open-watcom-v2) on Linux: `WATCOM=/opt/watcom sh build.sh`. The output goes
to `out/`, with lowercase copies in `out/dist/`.

The driver is 16-bit compact model, 286 code (`-2`: no FS/GS), with `-zu -zdp` (SS != DS in kernel context, DS pinned to DGROUP), with no C runtime startup,
linked as `format os2 dll initglobal`, data segment first, and the NE flags patched to IBM's 8009h.

## Testing without hardware

`emu/harness.py` loads the real `AIROWL.OS2` NE binary into [Unicorn](https://www.unicorn-engine.org/). It fakes the DevHlp
interface, DOSCALLS, PROTMAN and a protocol, and models the 82365 controller, the PIC and the card down to the register level:

```
python3 emu/harness.py out/AIROWL.OS2
```

It covers IRQ and polled modes, binding, transmit with every pointer type, receive, TransferData from inside the lookahead,
filtering, the resource search (busy ports, owned/noisy/unwired IRQs), TXPOWER, the status IOCtl, and the verbose build. Every bug found on
real hardware went back into it as a test:

- **0.2** trapped at INIT: GDT selectors are ring 0 but INIT runs at ring 3. It now uses PhysToUVirt.
- **0.4** dropped received frames if the protocol never sent OpenAdapter.
- **0.6** trapped writing to the screen from the interrupt handler during the boot-time wait.
- **0.10** trapped the kernel (TRAP 000E) once the IBM requester loaded. Built as 386 code, the driver used FS/GS as
  scratch registers; it is now 286 code and the entry points save FS, GS and the full 32-bit registers.
- **0.8** sent garbage: OS/2 TCP/IP passes NDIS buffer pointer types other than 0/1. As in IBM's driver, anything non-zero
  is a virtual pointer.

## Credits and license

BSD 3-clause, see [LICENSE](LICENSE). The card's register map and command sequences come from the BSD-licensed half of the Linux
`airo` driver (Benjamin Reed and contributors). The owl is ours.

## OWLCS: our own PC Card Services

`OWLCS.SYS` replaces IBM's `PCMCIA.SYS` + `IBM2SS01.SYS` on 82365-type sockets (ThinkPad 7xx): `BASEDEV=OWLCS.SYS`
in place of both. Same `PCMCIA$` device and calling convention, so AIROWL and IBM's clients work unchanged.
Cards stay powered while inserted, insertions and removals are polled (no status-change IRQ), and a card that loses
power in a suspend gets its configuration back. `CSSTAT /LOG` shows what it is doing. IBM's PC Card Director works
with it (OWLCS 0.3: the Card Services IOCtl and IBM's private calls it uses). Details in `cs/README.TXT`.
