# SR1010 switch diagnostics

`bridge fdb show` cannot show dynamic addresses learned by RTL8372N CPU
port 8 in FID 0. This optional module reads the switch through the driver's
MDIO helpers. It leaves learning, forwarding masks and FDB entries intact.
The firmware build does not include the module.

Build with the OpenWrt cross toolchain on PATH and STAGING_DIR exported.
Use the exact configured kernel build that produced the running firmware,
including Module.symvers.

```sh
out=$(mktemp -d)
./build.sh /path/to/linux-7.3.10 "$out"
```

Copy `$out/sr1010_l2.ko` and `watch.sh` into a private directory under
`/tmp` on the SR1010. With one LAN client connected, run these commands
in that directory as root. The sampler uses debugfs, ethtool and bridge.

```sh
insmod ./sr1010_l2.ko
cat /sys/kernel/debug/sr1010_l2
nohup sh ./watch.sh "$PWD" </dev/null >watch.log 2>&1 &
cat state
```

Wait for `armed`, connect a second LAN client, then generate broadcast
traffic from each client and test unicast in both directions. The sampler
waits up to ten minutes for a link change and logs locally through a
management outage. Keep the router powered until you retrieve `trace`.
Use `touch stop` to finish early. After `done` or `unused`, run
`rmmod sr1010_l2`.

The four link bits are LAN1 through LAN4. Compare each client's software
bridge port against `uc=` entries, and track the CPU RX discard counter.
A client on port 8 with `fid=0 static=0` indicates learning from a frame
sent by the software bridge. In standalone mode expect zero learning
limits on ports 4 through 8 and no dynamic client entries on port 8.
`uc=wrap` indicates the hardware cursor returned to the first entry.
`uc=truncated` means only the first 24 entries were sampled. A snapshot
with `error=` or truncation cannot establish that an address is absent.

For a live bridge offload test, keep two LAN clients exchanging traffic
while toggling `/sys/module/dsa_core/parameters/bridge_offload`. Check
that both client MACs appear on their hardware ports with offload on.
After switching it off, check for dynamic entries on **all** standalone
ports, including the CPU port. Test a fresh TCP connection and ping in
the reverse direction. If either fails, stop the load and repeat with
offload still off, saving the table before changing the setting again.
This distinguishes a transient interruption of the original stream from
unicast loss that persists across connections.
