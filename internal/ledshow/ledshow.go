// Package ledshow generates front-panel LED patterns and keeps multiple
// switches showing the same one in step.
//
// # Why this is pure functions of time, not a stateful animator
//
// Two independent switches are going to render this canvas from two
// independent processes, each on its own board, with no link between them
// during the show beyond their clocks. The only way that stays synchronized
// without a running control channel is if a frame is a pure function of
// (width, height, elapsed-time-since-a-shared-epoch): given the same epoch and
// the same wall-clock time, two processes compute the identical frame without
// exchanging a single message. NTP-synced clocks are good to well under the
// time a human eye resolves a lit port, so this is the cheap and robust
// approach -- no realtime messaging to keep working for the length of a video
// take, nothing to reconnect if one box's SSH session hiccups.
//
// The cost is that a Pattern cannot carry its own evolving state between
// calls (no "remember where the sweep was last frame"); it must derive
// position from t directly. See patterns.go for how Life -- which looks
// inherently stateful -- is kept pure anyway.
package ledshow

import "github.com/salvaged-silicon/nosaic-switch/internal/platformhal"

// Frame is one rendered image, row-major: Frame[y][x].
type Frame [][]platformhal.LEDState

// NewFrame returns a blank (all-off) frame of the given size.
func NewFrame(w, h int) Frame {
	f := make(Frame, h)
	for y := range f {
		f[y] = make([]platformhal.LEDState, w)
	}
	return f
}

// Pattern renders the canvas at time t seconds since the show's epoch. t may
// be negative (the epoch is still in the future, e.g. while boxes are
// settling into position before a synchronized start) -- a pattern should
// treat that as "not started" rather than panic or wrap.
type Pattern func(w, h int, t float64) Frame

// Registry is every built-in pattern, by name, for CLI lookup.
var Registry = map[string]Pattern{
	"chase": Chase,
	"cylon": Cylon,
	"rain":  Rain,
	"life":  Life,
	"pulse": Pulse,
}

// Names lists registered patterns in a stable order, for usage text.
func Names() []string {
	// Fixed list rather than a sorted map walk: this is the order they read
	// best as a choreographed sequence, boot-up through finale, and that is
	// worth keeping stable even if the map grows.
	order := []string{"chase", "cylon", "rain", "life", "pulse"}
	out := make([]string, 0, len(order))
	for _, n := range order {
		if _, ok := Registry[n]; ok {
			out = append(out, n)
		}
	}
	return out
}
