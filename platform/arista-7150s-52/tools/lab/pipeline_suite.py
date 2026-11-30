#!/usr/bin/env python3
"""The 7150S forwarding pipeline, judged by what happens to frames.

Each case sends a few frames into the 7150S from the AS5610 it is cabled to
(swp6 <-> et1, swp7 <-> et2) and records where they went: up to the CPU (RX
on the 7150S's et/vlan taps), out of the ASIC (RX on the AS5610's ports), and
what the 7150S's kernel sent back (TX on its taps). The disposition, not the
register contents, is what a pipeline has to get right, so this is the
acceptance test for any change to the pipeline's configuration.

usage: pipeline_suite.py [--record FILE] [--expect FILE] [CASE...]

  --record FILE   write the observed dispositions (a baseline)
  --expect FILE   compare with a baseline; exit 1 on any difference

Needs /tmp/sniff on the 7150S (the x86 build of sniff.c) and /tmp/sendraw and
/tmp/sniff on the AS5610 (PowerPC builds). The lab's addresses are below."""
import json, subprocess, sys, threading, time

SW = 'root@10.10.33.2'        # the 7150S, management
AS = 'root@10.10.35.2'        # the AS5610 it is cabled to
RMAC = '444ca8315dab'         # the 7150S's router MAC
ET1, ET2 = '10.101.101.26', '10.101.101.34'
PEER1, PEER2 = '10.101.101.25', '10.101.101.33'          # swp6, swp7
PMAC1, PMAC2 = '023581caae54', '023581caae55'
PEER1_V6 = '2001:470:882d:1024::2'
SVI_ADDR, SVI_HOST = '10.200.0.1', '10.200.0.2'   # the svi cases' VLAN 100
SSH = ['ssh', '-o', 'ConnectTimeout=8', '-o', 'BatchMode=yes', '-o', 'StrictHostKeyChecking=no',
       '-o', 'UserKnownHostsFile=/dev/null', '-o', 'LogLevel=ERROR']

def sh(host, cmd, timeout=120):
    return subprocess.run(SSH + [host, cmd], capture_output=True, text=True, timeout=timeout).stdout

# ---- frames ----
def ip4(src, dst, proto, payload, ident, ttl=64, tos=0, bad=False):
    import struct, socket
    hd = bytearray(struct.pack('!BBHHHBBH4s4s', 0x45, tos, 20 + len(payload), ident, 0, ttl, proto, 0,
                               socket.inet_aton(src), socket.inet_aton(dst)))
    s = sum(struct.unpack('!10H', hd)); s = (s & 0xffff) + (s >> 16); s = (s & 0xffff) + (s >> 16)
    ck = ~s & 0xffff
    hd[10:12] = struct.pack('!H', ck ^ (0x0100 if bad else 0))
    return bytes(hd) + payload
def udp(sp, dp, data=b'\0' * 18):
    import struct
    return struct.pack('!HHHH', sp, dp, 8 + len(data), 0) + data
def icmp_echo(ident, seq):
    import struct
    b = bytearray(struct.pack('!BBHHH', 8, 0, 0, ident, seq) + b'NOSAIC-SUITE-PAD-PAD')
    s = sum(struct.unpack('!%dH' % (len(b) // 2), b)); s = (s & 0xffff) + (s >> 16); s = (s & 0xffff) + (s >> 16)
    b[2:4] = struct.pack('!H', ~s & 0xffff)
    return bytes(b)
def ip6(src, dst, nh, payload, flow, hl=64):
    import struct, socket
    return struct.pack('!IHBB', 0x60000000 | flow, len(payload), nh, hl) + socket.inet_pton(socket.AF_INET6, src) \
        + socket.inet_pton(socket.AF_INET6, dst) + payload
def eth(da, sa, et, body):
    f = bytes.fromhex(da) + bytes.fromhex(sa) + bytes.fromhex(et) + body
    return f + b'\0' * max(0, 60 - len(f))
def arp_req(sha, spa, tpa):
    import struct, socket
    return struct.pack('!HHBBH', 1, 0x0800, 6, 4, 1) + bytes.fromhex(sha) + socket.inet_aton(spa) + b'\0' * 6 + socket.inet_aton(tpa)

# A case: (name, mode, ingress, frame bytes, signature bytes, offset of the
# signature in the frame). A frame is attributed to a case when its bytes at
# the offset equal the signature; kernel replies carry the signature too
# (ICMP echo id, ARP sender address, quoted headers), searched anywhere.
def cases():
    C = []
    def add(name, mode, ing, frame, sig):
        C.append(dict(name=name, mode=mode, ing=ing, frame=frame.hex(), sig=sig.hex()))
    import struct, socket
    # routed: et1 and et2 are routed ports
    f = eth(RMAC, PMAC2, '0800', ip4(PEER2, PEER1, 17, udp(40000, 40001), 0x5101)); add('v4-transit', 'routed', 'swp7', f, f[14 + 4:14 + 6])
    f = eth(RMAC, PMAC2, '86dd', ip6('2001:470:882d:1032::2', PEER1_V6, 17, udp(40000, 40001), 0x51002)); add('v6-transit', 'routed', 'swp7', f, f[15:18])
    f = eth(RMAC, PMAC2, '0800', ip4(PEER2, PEER1, 17, udp(40000, 40001), 0x5103, ttl=1)); add('v4-ttl1', 'routed', 'swp7', f, f[18:20])
    f = eth(RMAC, PMAC2, '0800', ip4(PEER2, PEER1, 17, udp(40000, 40001), 0x5104, bad=True)); add('v4-badck', 'routed', 'swp7', f, f[18:20])
    f = eth(RMAC, PMAC2, '0800', ip4(PEER2, ET2, 1, icmp_echo(0x5105, 1), 0x5105)); add('v4-to-me', 'routed', 'swp7', f, f[18:20])
    f = eth(RMAC, PMAC2, '0800', ip4(PEER2, ET1, 1, icmp_echo(0x5106, 1), 0x5106)); add('v4-to-other-if', 'routed', 'swp7', f, f[18:20])
    f = eth('ffffffffffff', PMAC2, '0806', arp_req(PMAC2, '10.101.101.37', ET2)); add('arp-req', 'routed', 'swp7', f, f[28:32])
    f = eth('01005e000005', PMAC2, '0800', ip4(PEER2, '224.0.0.5', 89, b'\x02\x01' + b'\0' * 30, 0x5108, ttl=1)); add('ospf-hello', 'routed', 'swp7', f, f[18:20])
    f = eth('333300000005', PMAC2, '86dd', ip6('fe80::35:81ff:feca:ae55', 'ff02::5', 89, b'\x03\x01' + b'\0' * 30, 0x51009, hl=1)); add('ospf6-hello', 'routed', 'swp7', f, f[15:18])
    f = eth('3333ff000034', PMAC2, '86dd', ip6('fe80::35:81ff:feca:ae55', 'ff02::1:ff00:34', 58, bytes([135, 0, 0, 0]) + b'\0' * 20, 0x5100a, hl=255)); add('nd-ns-mcast', 'routed', 'swp7', f, f[15:18])
    f = eth('0180c200000e', PMAC2, '88cc', b'\x02\x07\x04' + bytes.fromhex(PMAC2) + b'\x51\x0b'); add('lldp', 'routed', 'swp7', f, f[14:24])
    f = eth('0180c2000014', PMAC2, '0026', b'\xfe\xfe\x03\x83\x1b\x01\x00\x51\x0c'); add('isis-l1', 'routed', 'swp7', f, f[14:23])
    f = eth('ffffffffffff', PMAC2, '0800', ip4(PEER2, '255.255.255.255', 17, udp(68, 67), 0x510d)); add('v4-bcast', 'routed', 'swp7', f, f[18:20])
    f = eth('01005e010101', PMAC2, '0800', ip4(PEER2, '239.1.1.1', 17, udp(5000, 5001), 0x510e)); add('v4-mcast-239', 'routed', 'swp7', f, f[18:20])
    f = eth('02aaaaaa0001', PMAC2, '0800', ip4(PEER2, PEER1, 17, udp(40000, 40001), 0x510f)); add('foreign-dmac', 'routed', 'swp7', f, f[18:20])
    f = eth(RMAC, PMAC2, '0800', ip4(PEER2, '10.99.99.99', 17, udp(40000, 40001), 0x5110)); add('v4-no-route', 'routed', 'swp7', f, f[18:20])
    # switched: both ports access VLAN 100, no SVI
    f = eth('ffffffffffff', '02bbbbbb0011', '0800', ip4('10.200.0.1', '10.200.0.255', 17, udp(1, 2), 0x5201)); add('l2-bcast', 'vlan', 'swp7', f, f[18:20])
    # a DMAC no run has used, so never learned (the FM6000 does not age yet)
    f = eth('02cc%08x' % (int(time.time() * 1000) & 0xffffffff), '02bbbbbb0012', '0800', ip4('10.200.0.1', '10.200.0.2', 17, udp(1, 2), 0x5202)); add('l2-unknown-uc', 'vlan', 'swp7', f, f[18:20])
    f = eth('01005e7f0001', '02bbbbbb0013', '0800', ip4('10.200.0.1', '239.255.0.1', 17, udp(1, 2), 0x5203)); add('l2-mcast', 'vlan', 'swp7', f, f[18:20])
    f = eth('02dddddd0014', '02eeeeee0014', '0800', ip4('10.200.0.3', '10.200.0.4', 17, udp(1, 2), 0x5204)); add('l2-learn-a', 'vlan', 'swp6', f, f[18:20])
    f = eth('02eeeeee0014', '02dddddd0014', '0800', ip4('10.200.0.4', '10.200.0.3', 17, udp(1, 2), 0x5205)); add('l2-known-uc', 'vlan', 'swp7', f, f[18:20])
    f = eth('0180c2000000', '02bbbbbb0016', '0027', b'\x42\x42\x03\x00\x00\x02\x02\x52\x06'); add('l2-bpdu', 'vlan', 'swp7', f, f[14:23])
    # svi: et2 an access port of VLAN 100, whose SVI vlan100 is 10.200.0.1/24;
    # et1 stays routed. A host behind et2 talks to the SVI and is routed out
    # of et1; traffic routed in from et1 towards an unknown host gleans.
    f = eth(RMAC, '02bbbbbb0021', '0800', ip4(SVI_HOST, SVI_ADDR, 1, icmp_echo(0x5301, 1), 0x5301)); add('svi-to-me', 'svi', 'swp7', f, f[18:20])
    f = eth('ffffffffffff', '02bbbbbb0022', '0806', arp_req('02bbbbbb0022', '10.200.0.3', SVI_ADDR)); add('svi-arp', 'svi', 'swp7', f, f[28:32])
    f = eth(RMAC, '02bbbbbb0023', '0800', ip4(SVI_HOST, PEER1, 17, udp(40000, 40001), 0x5303)); add('svi-routed-out', 'svi', 'swp7', f, f[18:20])
    f = eth(RMAC, PMAC1, '0800', ip4(PEER1, '10.200.0.99', 17, udp(40000, 40001), 0x5304)); add('svi-routed-in', 'svi', 'swp6', f, f[18:20])
    # (their signature is 8 header bytes -- ID, flags, TTL, protocol,
    # checksum -- so an unrelated kernel frame cannot match by chance)
    # learn: et1 and et2 access ports of VLAN 100, which has an SVI, so a
    # flood reaches the CPU and a learned destination does not -- the one
    # way to tell, with two ports, known unicast from a flood
    f = eth('ffffffffffff', '02dddddd0031', '0800', ip4('10.200.0.31', '10.200.0.255', 17, udp(1, 2), 0x5401)); add('learn-src', 'learn', 'swp6', f, f[18:26])
    f = eth('02dddddd0031', '02dddddd0032', '0800', ip4('10.200.0.32', '10.200.0.31', 17, udp(1, 2), 0x5402)); add('learn-known-uc', 'learn', 'swp7', f, f[18:26])
    f = eth('02cd%08x' % (int(time.time() * 1000 + 7) & 0xffffffff), '02dddddd0033', '0800', ip4('10.200.0.33', '10.200.0.34', 17, udp(1, 2), 0x5403)); add('learn-unknown-uc', 'learn', 'swp7', f, f[18:26])
    return C

POINTS = [('cpu-et1', SW, 'et1'), ('cpu-et2', SW, 'et2'), ('out-et1', AS, 'swp6'), ('out-et2', AS, 'swp7')]
SVI_POINTS = POINTS + [('cpu-vlan100', SW, 'vlan100')]

def capture(points, secs):
    res = {}
    def one(name, host, ifc):
        res[name] = sh(host, f'/tmp/sniff {ifc} 5000 {secs}', timeout=secs + 30)
    th = [threading.Thread(target=one, args=p) for p in points]
    for t in th: t.start()
    return th, res

def classify(cs, res):
    out = {}
    for c in cs:
        sig = ' '.join(c['sig'][i:i + 2] for i in range(0, len(c['sig']), 2))
        o = {}
        for name, lines in res.items():
            for l in lines.splitlines():
                if sig not in l: continue
                d, rest = l.split(' ', 1)
                if name.startswith('out-'):
                    if d != 'RX': continue      # frames the AS5610 sent are its own
                    k = name
                else:
                    k = name + ('' if d == 'RX' else '-reply')
                o[k] = o.get(k, 0) + 1
        out[c['name']] = o
    return out

def settle():
    """Wait until both of the AS5610's addresses on et1 are resolved and the
    FIB has had time to install their host routes: until then transit to them
    is punted (a glean), which reads as a difference that is only timing."""
    for _ in range(20):
        sh(SW, f'ping -c 1 -W 1 {PEER1} >/dev/null; ping6 -c 1 -W 1 {PEER1_V6} >/dev/null', timeout=30)
        n4 = sh(SW, f'ip neigh show {PEER1}'); n6 = sh(SW, f'ip -6 neigh show {PEER1_V6}')
        if 'lladdr' in n4 and 'lladdr' in n6:
            time.sleep(3)           # the FIB reprograms within a second or two
            return True
        time.sleep(2)
    print('settle: neighbours not resolved -- transit cases may read as punts')
    return False

def run(cs, mode):
    points = POINTS
    if mode == 'vlan':
        sh(SW, 'nosaic vlan add 100; nosaic switchport et1 access 100; nosaic switchport et2 access 100')
        time.sleep(3)
    elif mode == 'svi':
        sh(SW, f'nosaic vlan add 100; nosaic switchport et2 access 100; nosaic svi add 100; '
               f'sleep 2; ip addr add {SVI_ADDR}/24 dev vlan100; ip link set vlan100 up')
        time.sleep(5)
        points = SVI_POINTS
    elif mode == 'learn':
        sh(SW, 'nosaic vlan add 100; nosaic switchport et1 access 100; nosaic switchport et2 access 100; '
               'nosaic svi add 100; sleep 2; ip link set vlan100 up')
        time.sleep(5)
        points = SVI_POINTS
    elif mode == 'routed':
        settle()
    secs = 8 + 3 * len(cs)
    th, res = capture(points, secs)
    time.sleep(3)
    for c in cs:
        sh(AS, f"/tmp/sendraw {c['ing']} 3 {c['frame']} >/dev/null")
        time.sleep(1.2)
    for t in th: t.join()
    if mode == 'vlan':
        sh(SW, 'nosaic switchport et1 none; nosaic switchport et2 none; nosaic vlan del 100')
        time.sleep(10)
    elif mode == 'svi':
        sh(SW, 'nosaic svi del 100; nosaic switchport et2 none; nosaic vlan del 100')
        time.sleep(10)
    elif mode == 'learn':
        sh(SW, 'nosaic svi del 100; nosaic switchport et1 none; nosaic switchport et2 none; nosaic vlan del 100')
        time.sleep(10)
    return classify(cs, res)

def main():
    args = sys.argv[1:]; rec = exp = None
    if '--record' in args: i = args.index('--record'); rec = args[i + 1]; del args[i:i + 2]
    if '--expect' in args: i = args.index('--expect'); exp = args[i + 1]; del args[i:i + 2]
    cs = [c for c in cases() if not args or c['name'] in args]
    # /tmp is empty after a reboot: without the sniffers every CPU case
    # reads as "nothing arrived" (install384/385 looked broken for that)
    for host, tools in ((SW, '/tmp/sniff'), (AS, '/tmp/sniff /tmp/sendraw')):
        if 'missing' in sh(host, f'for t in {tools}; do [ -x $t ] || echo missing $t; done'):
            sys.exit(f'{host}: {tools} needed -- copy them first (see the docstring)')
    got = {}
    for mode in ('routed', 'vlan', 'svi', 'learn'):
        m = [c for c in cs if c['mode'] == mode]
        if m: got.update(run(m, mode))
    for c in cs:
        print(f"{c['name']:16s} {c['mode']:6s} {json.dumps(got[c['name']], sort_keys=True)}")
    if rec: json.dump(got, open(rec, 'w'), indent=1, sort_keys=True)
    if exp:
        want = json.load(open(exp)); bad = 0
        for k, v in got.items():
            w = want.get(k)
            # counts of 3 vs 2 are noise; compare where frames went
            if w is not None and set(w) != set(v):
                print(f'DIFFERS {k}: baseline {w}, now {v}'); bad += 1
        print('pipeline suite:', 'ok' if not bad else f'{bad} cases differ')
        sys.exit(1 if bad else 0)

if __name__ == '__main__':
    main()
