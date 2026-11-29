def chain(fr):
    """The IPv6 extension chain of a test frame, and whether any length is
    beyond what EOS's counter handles (>= 8 units for 0/43/60)."""
    for i0 in (12,20):
        i=i0
        while fr[i:i+2] in (b'\x81\x00',b'\x88\xa8') and i<i0+12: i+=4
        if fr[i:i+2]==b'\x86\xdd': break
    else: return None,False
    i+=2
    if i+40>len(fr): return 'short',False
    nh=fr[i+6]; i+=40; out=[]; long_=False
    while nh in (0,43,60,44,51) and i+2<=len(fr):
        if nh==44: out.append(f'44(off={int.from_bytes(fr[i+2:i+4],"big")>>3},M={fr[i+3]&1})'); ln=8
        elif nh==51: out.append(f'51(len={fr[i+1]})'); ln=(fr[i+1]+2)*4
        else:
            out.append(f'{nh}(len={fr[i+1]})'); ln=(fr[i+1]+1)*8
            if fr[i+1]>=8: long_=True
        nh=fr[i]; i+=ln
    out.append(f'->{nh} at {i}/{len(fr)}')
    return ' '.join(out),long_

def justified(fr):
    """Differences from EOS that are EOS's own quirks, not ours to copy:
    an extension header of 8+ units (EOS counts its length mod 16), an AH
    of 15+ units (likewise), and DMACs 01:1b:19:00:xx:xx other than :00:00
    (EOS leaves those unparsed)."""
    if fr[:4]==bytes.fromhex('011b1900') and fr[4:6]!=b'\0\0': return 'dmac 01:1b:19:00:xx:xx'
    # IPv4 with options carrying IP-in-IP: EOS parses the inner header then,
    # and only then
    for i0 in (12,16,20,24,28):
        if fr[i0:i0+2]==b'\x08\x00' and len(fr)>i0+12 and fr[i0+2]>>4==4 and fr[i0+2]&15>5 and fr[i0+11]==4:
            return 'ip-in-ip after options'
    ch,lng=chain(fr)
    if lng: return 'long ext header'
    # an IPv6 later fragment is followed by payload, not headers: what
    # either program makes of the bytes there is a guess
    if ch:
        import re
        m=re.search(r'44\(off=(\d+)',ch)
        if m and int(m.group(1))!=0 and not ch.endswith(m.group(0)) and re.search(r'44\(off=[1-9]\d*,M=\d\) (0|43|60|51|44)\(',ch): return 'headers after a later fragment'
    if ch and '51(len=' in ch:
        import re
        if any(int(x)>=15 for x in re.findall(r'51\(len=(\d+)\)',ch)): return 'long AH'
    return None
