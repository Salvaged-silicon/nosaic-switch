// SPDX-License-Identifier: GPL-2.0-only
//
// Copyright (C) the NOSaic authors.
//
// THIS PACKAGE IS GPL-2.0. THE REST OF NOSAIC IS APACHE-2.0.
//
// The SMBus accelerator protocol here is ported from Arista's GPL-2.0
// scd-smbus.c (scd_smbus_master_xfer). Transcribing a driver's bitfield layout
// and transfer sequence produces a derivative work, so the licence follows it.
// Reading a register *map* is fact-gathering and does not, which is why the
// rest of the platform HAL is unaffected.
//
// It lives in its own package so the licence boundary is a package boundary
// rather than a comment somebody has to notice. See LICENSE and README.md
// beside this file.
//
// It knows nothing about NOSaic: register access is injected, so this package
// depends on no other part of the tree and can be lifted out whole.

package scdsmbus

import (
	"fmt"
	"time"
)

// Registers is memory-mapped access to the device this master lives on.
//
// Injected rather than imported so this package depends on nothing else. The
// caller owns the mapping and the bounds checking.
type Registers interface {
	Read32(off int) uint32
	Write32(off int, v uint32)
	// Len is the size of the mapping, so a transfer can refuse to address
	// past it rather than reading whatever follows.
	Len() int
}

// Master is one SMBus accelerator block.
type Master struct {
	r Registers
	// bases is where each accelerator lives, by index. Empty means the
	// regular stride below.
	bases []int
}

// New returns a master over the given register access, with the accelerators
// at the regular stride.
func New(r Registers) *Master { return &Master{r: r} }

// NewAt returns a master whose accelerators are at the given base addresses,
// by index.
//
// ⚠ THE STRIDE IS NOT UNIVERSAL. It holds on the board this was written
// against, where nine accelerators sit at 0x8000 every 0x80. It does not hold
// on the 7050TX-64, whose second accelerator -- the one carrying every QSFP
// module's EEPROM -- is at 0x9400 and not at 0x8080. Computing that address
// reads a part of the FPGA that answers nothing, so every module read returned
// "no response" and the board could never see a transceiver's own view of
// itself: TX disable, TX fault, loss of signal.
func NewAt(r Registers, bases []int) *Master { return &Master{r: r, bases: bases} }

// The SCD carries nine SMBus accelerators at 0x8000, stride 0x80. Everything
// on the board that is not on the PCI bus hangs off one of them: the thermal
// sensors, the fan controller, the power supplies.
const (
	smbStride  = 0x80
	smbBase0   = 0x8000
	smbReqOff  = 0x10
	smbCSOff   = 0x20
	smbRespOff = 0x30

	// Defaults from the driver's per-address bus_params. Inventing values here
	// happens to read some devices and is not what the reference does.
	smbParamT  = 1
	smbParamED = 0
)

func (m *Master) base(accel int) int {
	if accel >= 0 && accel < len(m.bases) && m.bases[accel] > 0 {
		return m.bases[accel]
	}
	return smbBase0 + smbStride*accel
}

// smbReq packs one request word.
//
//	d:8 ss:6 ed:1 br:1 dat:2 t:2 sp:1 da:1 dod:1 st:1 bs:4 ti:4
func smbReq(d, ss, ed, br, t, sp, da, dod, st, bs, ti uint32) uint32 {
	return (d & 0xff) | (ss&0x3f)<<8 | (ed&1)<<14 | (br&1)<<15 |
		(t&3)<<18 | (sp&1)<<20 | (da&1)<<21 | (dod&1)<<22 |
		(st&1)<<23 | (bs&0xf)<<24 | (ti&0xf)<<28
}

func csNRS(v uint32) uint32 { return v & 0x3ff }
func csNRQ(v uint32) uint32 { return (v >> 16) & 0x3ff }
func csBRB(v uint32) uint32 { return (v >> 26) & 1 }
func csFE(v uint32) uint32  { return (v >> 30) & 1 }

const smbRst = 1 << 31

// smbEnter puts an accelerator into a state where a transfer can start.
func (m *Master) smbEnter(base int) error {
	cs := m.r.Read32(base + smbCSOff)

	// A reset left asserted must be released first, and it is not covered by
	// the busy test below: an idle-but-held master reads with every one of
	// those fields clear and only the reset bit set, so the test passes and
	// the master stays down.
	if cs&smbRst != 0 {
		m.r.Write32(base+smbCSOff, cs&^uint32(smbRst))
		time.Sleep(time.Millisecond)
		cs = m.r.Read32(base + smbCSOff)
	}
	if csFE(cs) == 0 && csBRB(cs) == 0 && csNRQ(cs) == 0 && csNRS(cs) == 0 {
		return nil
	}

	m.r.Write32(base+smbCSOff, cs|smbRst)
	for d := time.Millisecond; d <= 8*time.Millisecond; d *= 2 {
		time.Sleep(d)
		cs = m.r.Read32(base + smbCSOff)
		if csFE(cs) == 0 && csBRB(cs) == 0 && csNRQ(cs) == 0 && csNRS(cs) == 0 {
			// Release it. Leaving the reset asserted holds the master down and
			// every later transfer on that accelerator reports no response.
			m.r.Write32(base+smbCSOff, cs&^uint32(smbRst))
			return nil
		}
	}
	return fmt.Errorf("SMBus accelerator would not reset, cs=%#08x", cs)
}

// An SMBus read-byte-data is two i2c messages -- write the register index,
// then read a byte -- so the transfer size is four words and the accelerator
// is fed four requests. The last response carries the data.
// ReadReg reads one register from one device.
func (m *Master) ReadReg(accel, bus, addr, reg int) (byte, error) {
	base := m.base(accel)
	if base+smbRespOff+4 > m.r.Len() {
		return 0, fmt.Errorf("SMBus accelerator %d is past the mapped BAR", accel)
	}
	if err := m.smbEnter(base); err != nil {
		return 0, err
	}

	const ss = 4
	b, ti := uint32(bus), uint32(0)
	next := func() uint32 { v := ti; ti++; return v }

	// msg 0: write the register index
	m.r.Write32(base+smbReqOff, smbReq(uint32(addr)<<1, ss, 0, 0, smbParamT, 0, 0, 1, 1, b, next()))
	m.r.Write32(base+smbReqOff, smbReq(uint32(reg), 0, smbParamED, 0, smbParamT, 0, 0, 1, 0, b, next()))
	// msg 1: read one byte back. sp=1 marks the last word.
	m.r.Write32(base+smbReqOff, smbReq(uint32(addr)<<1|1, 0, 0, 0, smbParamT, 0, 0, 1, 1, b, next()))
	m.r.Write32(base+smbReqOff, smbReq(0, 0, smbParamED, 0, smbParamT, 1, 0, 0, 0, b, next()))

	var cs uint32
	for i := 0; i < 200; i++ {
		cs = m.r.Read32(base + smbCSOff)
		if csNRS(cs) >= ss {
			break
		}
		time.Sleep(time.Millisecond)
	}
	cs = m.r.Read32(base + smbCSOff)
	if csNRS(cs) == 0 {
		return 0, fmt.Errorf("SMBus a%d b%d %#02x reg %#02x: no response, cs=%#08x",
			accel, bus, addr, reg, cs)
	}

	var resp uint32
	for i := uint32(0); i < csNRS(cs); i++ {
		resp = m.r.Read32(base + smbRespOff)
	}
	switch {
	case resp>>10&1 != 0:
		return 0, fmt.Errorf("SMBus %#02x reg %#02x: no acknowledgement (nothing at that address)", addr, reg)
	case resp>>9&1 != 0:
		return 0, fmt.Errorf("SMBus %#02x reg %#02x: timeout", addr, reg)
	case resp>>8&1 != 0:
		return 0, fmt.Errorf("SMBus %#02x reg %#02x: bus error", addr, reg)
	}
	return byte(resp & 0xff), nil
}

// Msg is one i2c message of a raw transfer: a write of Data, or, when Read is
// set, a read of Len bytes.
type Msg struct {
	Read bool
	Data []byte
	Len  int
}

// LastResp is the raw response words of the most recent Xfer, for bring-up
// debugging of devices whose framing is not yet established.
var LastResp []uint32

// Xfer runs a raw i2c transfer -- the messages back to back with a repeated
// start between them -- and returns the bytes read, in order.
//
// The same request stream ReadReg and WriteReg build, generalised: one word
// per byte, the address word of each message starts it, the first word of the
// whole transfer carries the word count, and the last one stops the bus.
// Devices that are not SMBus-shaped need it, such as a switch chip's
// management slave that takes a 24-bit register address and 32-bit data.
func (m *Master) Xfer(accel, bus, addr int, msgs []Msg) ([]byte, error) {
	base := m.base(accel)
	if base+smbRespOff+4 > m.r.Len() {
		return nil, fmt.Errorf("SMBus accelerator %d is past the mapped BAR", accel)
	}
	total := 0
	for _, g := range msgs {
		total++
		if g.Read {
			total += g.Len
		} else {
			total += len(g.Data)
		}
	}
	if total < 2 || total > 0x3f {
		return nil, fmt.Errorf("i2c transfer of %d words is outside 2..63", total)
	}
	if err := m.smbEnter(base); err != nil {
		return nil, err
	}

	b, ti, n := uint32(bus), uint32(0), 0
	// A read byte is acknowledged by the master unless it is the last word of
	// the transfer (da); without that the slave stops driving after the first
	// byte and the rest read back as all-ones.
	put := func(d, st, dod uint32, rd bool) {
		ss := uint32(0)
		if n == 0 {
			ss = uint32(total)
		}
		sp, da := uint32(0), uint32(0)
		if n == total-1 {
			sp = 1
		}
		if rd && sp == 0 {
			da = 1
		}
		m.r.Write32(base+smbReqOff, smbReq(d, ss, smbParamED, 0, smbParamT, sp, da, dod, st, b, ti&0xf))
		ti++
		n++
	}
	nread := 0
	for _, g := range msgs {
		if g.Read {
			put(uint32(addr)<<1|1, 1, 1, false)
			for i := 0; i < g.Len; i++ {
				put(0, 0, 0, true)
			}
			nread += g.Len
		} else {
			put(uint32(addr)<<1, 1, 1, false)
			for _, c := range g.Data {
				put(uint32(c), 0, 1, false)
			}
		}
	}

	var cs uint32
	for i := 0; i < 200; i++ {
		cs = m.r.Read32(base + smbCSOff)
		if csNRS(cs) >= uint32(total) {
			break
		}
		time.Sleep(time.Millisecond)
	}
	cs = m.r.Read32(base + smbCSOff)
	if csNRS(cs) == 0 {
		return nil, fmt.Errorf("SMBus a%d b%d %#02x: no response to %d-word transfer, cs=%#08x",
			accel, bus, addr, total, cs)
	}
	resp := make([]uint32, 0, csNRS(cs))
	for i := uint32(0); i < csNRS(cs); i++ {
		resp = append(resp, m.r.Read32(base+smbRespOff))
	}
	LastResp = resp
	for i, r := range resp {
		switch {
		case r>>10&1 != 0:
			return nil, fmt.Errorf("SMBus %#02x word %d: no acknowledgement", addr, i)
		case r>>9&1 != 0:
			return nil, fmt.Errorf("SMBus %#02x word %d: timeout", addr, i)
		case r>>8&1 != 0:
			return nil, fmt.Errorf("SMBus %#02x word %d: bus error", addr, i)
		}
	}
	if len(resp) < total {
		return nil, fmt.Errorf("SMBus %#02x: %d responses to %d words", addr, len(resp), total)
	}
	// Read bytes come back in the responses to the read words, in order.
	out := make([]byte, 0, nread)
	k := 0
	for _, g := range msgs {
		k++
		if g.Read {
			for i := 0; i < g.Len; i++ {
				out = append(out, byte(resp[k]&0xff))
				k++
			}
		} else {
			k += len(g.Data)
		}
	}
	return out, nil
}

// Three request words rather than four: address and write bit, register
// index, data. There is no read phase and no repeated start.
// WriteReg writes one register on one device.
func (m *Master) WriteReg(accel, bus, addr, reg int, val byte) error {
	base := m.base(accel)
	if base+smbRespOff+4 > m.r.Len() {
		return fmt.Errorf("SMBus accelerator %d is past the mapped BAR", accel)
	}
	if err := m.smbEnter(base); err != nil {
		return err
	}

	const ss = 3
	b := uint32(bus)
	m.r.Write32(base+smbReqOff, smbReq(uint32(addr)<<1, ss, 0, 0, smbParamT, 0, 0, 1, 1, b, 0))
	m.r.Write32(base+smbReqOff, smbReq(uint32(reg)&0xff, 0, 0, 0, smbParamT, 0, 0, 1, 0, b, 1))
	m.r.Write32(base+smbReqOff, smbReq(uint32(val), 0, smbParamED, 0, smbParamT, 1, 0, 1, 0, b, 2))

	var cs uint32
	for i := 0; i < 200; i++ {
		cs = m.r.Read32(base + smbCSOff)
		if csNRS(cs) >= ss {
			break
		}
		time.Sleep(time.Millisecond)
	}
	cs = m.r.Read32(base + smbCSOff)
	if csNRS(cs) == 0 {
		return fmt.Errorf("SMBus a%d b%d %#02x reg %#02x: no response to write, cs=%#08x",
			accel, bus, addr, reg, cs)
	}
	for i := uint32(0); i < csNRS(cs) && i < 8; i++ {
		resp := m.r.Read32(base + smbRespOff)
		if resp>>8&1 != 0 || resp>>9&1 != 0 || resp>>10&1 != 0 {
			return fmt.Errorf("SMBus %#02x reg %#02x: write not acknowledged", addr, reg)
		}
	}
	return nil
}
