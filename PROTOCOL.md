# Goodix GF3206 ("Milan G") SPI protocol

Recovered from `gfspi.dll` v1.0.20.24 (ASUS UX370UAR, ACPI `GXFP3200`).
Function addresses (`FUN_...`) refer to that DLL (image base 0x180000000) as named by Ghidra; they are
references for anyone repeating the analysis. No Goodix code is included in this repository.

## Transport (FUN_18000ee04 / FUN_18000ece8 / FUN_18000edc8)

All register values are 16-bit big-endian on the wire. Each line below is one SPI transfer (CS asserted for its duration).

| Operation | Bytes |
|---|---|
| Write register | `F0 aH aL 00 01 vH vL` |
| Read N bytes | `F0 aH aL` then a second transfer: write `F1`, read N bytes (write-then-read, CS held) |
| Command | single byte, e.g. `C0` (idle), `C1` (FDT), `C2` (image), `CA` (nav), `C8` (sleep), `A1` |

The SPI mode and clock come from the ACPI `SpiSerialBus` resource, which Linux has already applied to `spi-GXFP3200:00`.

## Reset (FUN_180005770)

GPIO from ACPI: write 1, sleep 1 ms, write 0, sleep 1 ms, write 1, sleep 1 ms.

## Bring-up (device_enable, FUN_180005868)

1. Reset pulse, sleep 10 ms
2. write `0x124 = 0x0500` (clear interrupts), write `0x204 = 0x0000`
3. command `C0`, sleep 10 ms
4. read 4 bytes at `0x0000` → b0..b3; `id = b2<<24 | b3<<16 | b0<<8 | b1`; `id >> 8`:
   - `0x2202` → Milan F (108x88), `0x2207` → Milan E (176x64), `0x2208` → **Milan G (176x54) = GF3206**
   - retried up to 6 times

## Wake to idle (FUN_18000c00c)

Repeat up to 6 times: command `C0`, sleep 1 ms, read u16 `0x000E`; stop when it equals `0x0010`.
Then read `0x126`; if bit `0x400` is set, load config table 2 and the FDT base. Write `0x124 = 0x00FF`.

## Interrupt status (FUN_18000a250)

Read u16 `0x126`, acknowledge by writing the same value to `0x124`. `status & 0x7ff`:
- `0x008` image/nav data ready → read the data
- `0x002` FDT finger down, `0x200` FDT finger up
- bit `0x010` reset/ESD, `0x080`/`0x082` HBD, bit `0x400` reverse/abnormal (ESD)

Status can be **polled** instead of using the GPIO interrupt line.

## Config tables (FUN_18000b128, `addr=value`, written in order)

```
2 (init)   0ba=8001 0ca=0000 084=c6c8 086=c6ce 088=c7bf 08a=cfc3 08c=c8c8 08e=c9c9 090=bfbf 092=c2c2 094=c000 096=c200 098=0000 09a=0000 0d2=0000 0d4=0000 0d6=0000 0d8=0000 050=0501 0d0=0000 070=0000 072=5678 074=1234 026=1200 012=0403 020=4010
0 fdtdown  0ba=8001 12a=0082 022=2001 024=0014 0ca=0006 080=0001 05c=0100 056=2a02 058=0005 082=1580 066=0200 07c=4401 020=4010
1 fdtup    0ba=8001 12a=0200 022=2001 024=0014 080=0003 05c=0100 056=2a02 058=0005 066=0200 082=1380 07c=4401 020=4010
5 image    12a=0008 05c=0080 052=0008 054=0100 066=0200 07c=4401 228=0000 070=0001 072=5678 074=1234
6 nav      12a=0008 05c=0080 054=0100 062=0438 064=0010 066=0200 07c=4401 228=0000 022=2000 070=0000 072=5678 074=1234
```
(The DLL also has alternative tables for sensor sub-types 0x10/0x13, and tables 3/4/7; they are not needed for capture.)

## Image capture (FUN_18000b8b8 + FUN_18000bc70)

1. wake to idle (above)
2. config table 5, write `0x066 = 0x0200`, if OTP gives a value write `0x05C = <otp_5c>`
3. command `C2`, sleep 1 ms, write `0x054 = 0x0110` (start)
4. wait for status `0x008` (timeout 2 s)
5. read **17956 (0x4624)** bytes from address **`0xAAAA`**
6. CRC: CRC-32/MPEG-2 (poly 0x04C11DB7, init 0xFFFFFFFF, no reflection, no final xor) over the first 0x4620 bytes;
   the stored value is `buf[n+2]<<24 | buf[n+3]<<16 | buf[n]<<8 | buf[n+1]`
7. descramble (DecryptSwitch, default 1): seed = `reg[0x74]<<16 | reg[0x72]` (0x12345678); for each little-endian u16
   word i in `0..(len-4)/2`: `w ^= prng()` (FUN_180006f0c; see `prng_next` in `src/gf3206-hw.inc`)
8. unpack: 176 rows, row stride `(len-4)/176 = 102` bytes, the first 82 bytes of each row hold 54 pixels in 6-byte groups:
   `p0=(b0<<8|b1)&0xfff  p1=b3<<4|b0>>4  p2=(b5<<8|b2)&0xfff  p3=b4<<4|b5>>4`; the last group of a row has only 4 bytes (p0, p1)
9. output image (FUN_18000bc70 transpose): 54 rows x 176 columns, `out[r][c] = raw[c][r]`

## Calibration data (OTP, FUN_180009ba0 / FUN_180006a50)

Read 32 bytes; byte k = OTP(bank = k>>2, idx = k&3):
`0x102=0x20, 0x104=bank, 0x102=0x21, 0x102=0x20, 0x104=idx<<8, 0x102=0x22, 0x102=0x20`, then read u16 `0x106`, low byte.
Checked by FUN_180006d58 (checksum at byte 0x1e). If `b[0x16] != 0` and `b[0x16] + b[0x17] == 0xFF` (FUN_18000ae00): `reg5c = ((b16>>4)+1)*16`, `reg82_hi = ((((b16&0xF)+2)*0x6400 / reg5c) / 3) >> 4` (written into the high byte of 0x082). Otherwise neither is changed.

## Observed on real hardware (ASUS UX370UAR)

- Chip id reads `08 a4 00 22` → `0x002208a4`; register `0x0E` reads `0x0010` once idle. No reset pulse was needed.
- SPI mode 0 at 4.8 MHz (from ACPI). The 17,956-byte image read must be **one** transfer: load spidev with
  `bufsiz=32768` (the default of 4096 fails with EMSGSIZE).
- A frame takes about 40 ms. Polling status `0x126` for `0x008` works; the interrupt line is not used.
- The outermost row and column of pixels on every side read 0 (dead border); the usable area is 52 x 174.
  The driver uses 52 x 172 (the width must be a multiple of 4 for libfprint/pixman).
- Without a finger the image is a smooth field around 2500 with faint column stripes. A finger lowers the
  values by roughly 300-1100; ridge spacing is about 7 pixels.
