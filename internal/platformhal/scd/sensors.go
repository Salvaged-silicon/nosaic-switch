package scd

import (
	"fmt"
	"net"
	"os"
	"strconv"
	"strings"

	"github.com/salvaged-silicon/nosaic-switch/internal/platformhal"
	"github.com/salvaged-silicon/nosaic-switch/internal/platformhal/prefdl"
)

// Board identifies the switch from its prefdl SEEPROM.
//
// The SEEPROM is on a host i2c bus (the PIIX4 southbridge on Arista hardware),
// not on the SCD's own SMBus accelerators. Its bus and address come from the
// board.yml prefdl field; a board that does not state one returns ErrUnsupported.
func (s *SCD) Board() (platformhal.Identity, error) {
	if s.prefdl == nil {
		return platformhal.Identity{}, fmt.Errorf(
			"%w: board identity needs the prefdl SEEPROM address in board.yml "+
				"(see platform/arista-7050sx2-72q/docs/hardware.md)", platformhal.ErrUnsupported)
	}
	p, err := prefdl.Read(s.prefdl.Bus, s.prefdl.Addr)
	if err != nil {
		return platformhal.Identity{}, fmt.Errorf("reading board identity: %w", err)
	}
	id := platformhal.Identity{
		Model:    p.SKU,
		Serial:   p.Serial,
		Revision: p.HwRev,
		SID:      p.SID,
	}
	if m := p.MACAddress(); m != "" {
		mac, err := net.ParseMAC(m)
		if err == nil {
			id.MAC = mac
		}
	}
	return id, nil
}

// BoardMAC is the base MAC address the board was manufactured with.
//
// Separate from Board() because it has a different caller and a different
// consequence: an image that cannot name its model is untidy, and an image
// that cannot name its MAC comes up with a random one.
func (s *SCD) BoardMAC() (string, error) {
	if s.prefdl == nil {
		return "", fmt.Errorf("%w: this board does not state where its "+
			"identity EEPROM is", platformhal.ErrUnsupported)
	}
	p, err := prefdl.Read(s.prefdl.Bus, s.prefdl.Addr)
	if err != nil {
		return "", err
	}
	mac := p.MACAddress()
	if mac == "" {
		return "", fmt.Errorf("the prefdl at i2c-%d %#02x decoded but carries "+
			"no MAC", s.prefdl.Bus, s.prefdl.Addr)
	}
	return mac, nil
}

func readTrim(path string) string {
	b, err := os.ReadFile(path)
	if err != nil {
		return ""
	}
	return strings.TrimSpace(string(b))
}

func readInt(path string) (int, error) {
	s := readTrim(path)
	if s == "" {
		return 0, fmt.Errorf("empty")
	}
	return strconv.Atoi(s)
}

// SCD implements the full board contract.
var _ platformhal.HAL = (*SCD)(nil)
