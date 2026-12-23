AIROWL 0.1 - Cisco Aironet 340/350 PC Card driver for OS/2 (NDIS 2.0.1)
=======================================================================

Sets the PC Card socket up itself (Intel 82365-compatible controller at 3E0h, as in the
ThinkPad 7xx), so it needs no Card Services. Interrupt or polled operation. In interrupt mode
the system timer also picks up any interrupt that got lost. Sets SSID and WEP keys (40/104-bit)
from PROTOCOL.INI; the card does the encryption.

Files
  AIROWL.OS2    the driver             -> C:\IBMCOM\MACS
  AIROWL.NIF    MPTS description       -> C:\IBMCOM\MACS
  AIROSTAT.EXE  link, AP, signal, counters, log (AIROSTAT /LOG)
  AIROTEST.EXE  DOS: bring the card up and associate without any driver (boot this floppy)
  PROTOCOL.SNP  PROTOCOL.INI section to paste

First test under DOS (boot this floppy)
  A:\AIROWL\AIROTEST /IO=140 /SSID=yournet [/WEP=0123456789]
  It shows the socket registers, the card's CIS, MAC, firmware, then link changes and any
  frames heard for 20 seconds.

Install under OS/2
  1. Copy AIROWL.OS2 and AIROWL.NIF to C:\IBMCOM\MACS.
  2. CONFIG.SYS: replace   DEVICE=C:\IBMCOM\MACS\CISCOPCM.OS2
                    with   DEVICE=C:\IBMCOM\MACS\AIROWL.OS2
     It must stay after DEVICE=C:\IBMCOM\PROTMAN.OS2.
     For the first test REM out IBM's PC Card stack so nothing else touches the socket:
       REM BASEDEV=PCMCIA.SYS /P
       REM BASEDEV=IBM2SS01.SYS /D
       REM DEVICE=C:\OS2\MDOS\VPCMCIA.SYS
       REM DEVICE=C:\OS2\BOOT\AUTODRV2.SYS C:\OS2\AUTODRV2.INI
     TIMER0.SYS is not needed.
  3. PROTOCOL.INI: add the [AIROWL_nif] section from PROTOCOL.SNP and change the protocol's
     Bindings line from CISCO350_nif (or whatever it was) to AIROWL_nif.
  4. Reboot. The driver prints its settings while CONFIG.SYS loads; AIROSTAT /LOG shows them later.

PROTOCOL.INI keywords
  IOBASE     64-byte I/O window (default 0x140). On a 755CX avoid 0x180 (fast IR at 1A0h) and
             0x300 (Mwave MIDI at 330h).
  INTERRUPT  IRQ for the card, 0 = polled (default). Polled needs no IRQ and no TIMER0.SYS.
  SOCKET     0-3, default: the first socket with a card in it
  MEMWINDOW  free 4 KB at this paragraph (default 0xD000), used only during setup
  SSID       network name; leave out to keep the one stored on the card
  WEPKEY1-4  10 or 26 hex digits;  TXKEY = 1-4;  AUTH = "OPEN" or "SHARED"
  ADHOC      "YES" for ad-hoc;  CHANNEL = 1-14 (ad-hoc)
  WEPSAVE    "YES" also writes the keys into the card's flash (default: RAM only)

Not yet: suspend/resume (re-run after resume = reboot), card swapping, WPA (the 350 can't do
WPA2 at all; WPA-TKIP would need a supplicant).

Licence: BSD (see LICENSE). Card code derived from the Linux airo driver's BSD-licensed sources.
