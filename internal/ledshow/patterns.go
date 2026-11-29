package ledshow

import (
	"math"

	"github.com/salvaged-silicon/nosaic-switch/internal/platformhal"
)

// hash is a small deterministic integer hash (splitmix64's finalizer), used
// everywhere a pattern needs a "random-looking but reproducible from pure
// inputs" value -- a per-column phase, a seed grid -- without carrying a PRNG
// as state, which would break the pure-function-of-t contract this package
// depends on for cross-box sync.
func hash(x uint64) uint64 {
	x += 0x9e3779b97f4a7c15
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9
	x = (x ^ (x >> 27)) * 0x94d049bb133111eb
	return x ^ (x >> 31)
}

// hash01 maps a hash to a float in [0, 1).
func hash01(x uint64) float64 {
	return float64(hash(x)%1_000_000) / 1_000_000
}

// Chase is a lit band sweeping left to right and wrapping, like a theatre
// marquee. Full sweep takes about 2.5 s regardless of canvas width, so it
// reads at the same pace on a 13-wide panel and a 110-wide combined one.
func Chase(w, h int, t float64) Frame {
	f := NewFrame(w, h)
	if t < 0 || w == 0 {
		return f
	}
	const sweepSeconds = 2.5
	const bandFrac = 0.12 // band width as a fraction of the canvas
	pos := math.Mod(t/sweepSeconds, 1) * float64(w)
	band := math.Max(1, bandFrac*float64(w))
	for x := 0; x < w; x++ {
		d := math.Mod(float64(x)-pos+float64(w), float64(w))
		if d > float64(w)-band {
			d = float64(w) - d // wrap the band across the seam
		}
		on := d < band
		if !on {
			continue
		}
		for y := 0; y < h; y++ {
			f[y][x] = platformhal.LEDGreen
		}
	}
	return f
}

// Cylon is a Larson scanner: one bright point bouncing end to end, with a
// one-step amber afterimage trailing it to fake motion on hardware that has
// no real dimming. Full there-and-back takes about 1.6 s.
func Cylon(w, h int, t float64) Frame {
	f := NewFrame(w, h)
	if t < 0 || w == 0 {
		return f
	}
	const periodSeconds = 1.6
	phase := math.Mod(t/periodSeconds, 1)
	// Triangle wave 0..w-1..0 across the period.
	var pos float64
	if phase < 0.5 {
		pos = phase * 2 * float64(w-1)
	} else {
		pos = (1 - phase) * 2 * float64(w-1)
	}
	lead := int(math.Round(pos))
	for y := 0; y < h; y++ {
		for dx := -2; dx <= 2; dx++ {
			x := lead + dx
			if x < 0 || x >= w {
				continue
			}
			if dx == 0 {
				f[y][x] = platformhal.LEDGreen
			} else {
				f[y][x] = platformhal.LEDAmber
			}
		}
	}
	return f
}

// Rain is a Matrix-style per-column fall: each column has its own phase and
// speed, derived from its index so every box renders the identical pattern
// with no shared state beyond the column coordinate itself.
func Rain(w, h int, t float64) Frame {
	f := NewFrame(w, h)
	if t < 0 || h == 0 {
		return f
	}
	for x := 0; x < w; x++ {
		// Each column falls once every 0.9-1.7 s, starting at its own offset
		// so columns don't fall in lockstep.
		period := 0.9 + 0.8*hash01(uint64(x)*2+1)
		offset := hash01(uint64(x) * 2)
		phase := math.Mod(t/period+offset, 1)
		head := int(phase * float64(h+3)) // run past the bottom before resetting
		for y := 0; y < h; y++ {
			switch head - y {
			case 0:
				f[y][x] = platformhal.LEDGreen
			case 1, 2:
				f[y][x] = platformhal.LEDAmber
			}
		}
	}
	return f
}

// lifeGenSeconds is how long each Game of Life generation holds on screen.
const lifeGenSeconds = 0.35

// Life renders Conway's Game of Life, re-simulated from a fixed seed up to
// the generation that t falls in.
//
// # Staying a pure function of t
//
// A cellular automaton is inherently "today's frame depends on yesterday's",
// which looks incompatible with this package's pure-function contract. It
// isn't: generation N is a pure function of the seed and N, by definition --
// simulation is just how that function is evaluated. So this replays from
// generation 0 every call rather than keeping a running board as package
// state. That is wasteful compared to caching the last generation and
// stepping forward one tick, and deliberately so: caching ties correctness to
// call order (skip a frame, or call it from two goroutines, and a cached
// stepper gives the wrong answer or races), where a pure replay gives the
// identical frame no matter when, how often, or from which process it is
// asked for generation N. At the board sizes and generation counts a few
// minutes of video needs, replaying is not even measurably slow.
//
// If the board dies out or settles into a static/period-1..2 shape, that is
// visually boring on video, so a run that stops changing for a few
// generations is detected and reseeded -- deterministically, from the
// generation index, so this is still a pure function of t.
func Life(w, h int, t float64) Frame {
	if t < 0 || w == 0 || h == 0 {
		return NewFrame(w, h)
	}
	gen := int(t / lifeGenSeconds)
	board := lifeSeed(w, h, 0)
	stale := 0
	epoch := 0
	for g := 0; g < gen; g++ {
		next := lifeStep(board)
		if lifeEqual(board, next) {
			stale++
		} else {
			stale = 0
		}
		board = next
		if stale >= 6 {
			epoch++
			board = lifeSeed(w, h, epoch)
			stale = 0
		}
	}
	f := NewFrame(w, h)
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			if board[y][x] {
				f[y][x] = platformhal.LEDGreen
			}
		}
	}
	return f
}

func lifeSeed(w, h, epoch int) [][]bool {
	b := make([][]bool, h)
	for y := range b {
		b[y] = make([]bool, w)
		for x := range b[y] {
			b[y][x] = hash01(uint64(epoch)*1_000_003+uint64(y)*uint64(w)+uint64(x)) < 0.32
		}
	}
	return b
}

func lifeStep(b [][]bool) [][]bool {
	h := len(b)
	if h == 0 {
		return b
	}
	w := len(b[0])
	next := make([][]bool, h)
	for y := 0; y < h; y++ {
		next[y] = make([]bool, w)
		for x := 0; x < w; x++ {
			n := 0
			for dy := -1; dy <= 1; dy++ {
				for dx := -1; dx <= 1; dx++ {
					if dy == 0 && dx == 0 {
						continue
					}
					ny, nx := y+dy, x+dx
					if ny < 0 || ny >= h || nx < 0 || nx >= w {
						continue // a hard edge, not a wraparound torus: the
						// panel is a rectangle on a rack, not a loop.
					}
					if b[ny][nx] {
						n++
					}
				}
			}
			switch {
			case b[y][x]:
				next[y][x] = n == 2 || n == 3
			default:
				next[y][x] = n == 3
			}
		}
	}
	return next
}

func lifeEqual(a, b [][]bool) bool {
	for y := range a {
		for x := range a[y] {
			if a[y][x] != b[y][x] {
				return false
			}
		}
	}
	return true
}

// Pulse is a synchronized heartbeat across the whole canvas -- every lamp on
// the same board and, because this is a pure function of the shared epoch,
// every lamp on every board in the show, flashing together. Good as a closer:
// a combined chassis breathing as one unit rather than ports moving
// independently.
func Pulse(w, h int, t float64) Frame {
	f := NewFrame(w, h)
	if t < 0 {
		return f
	}
	const bpm = 50.0
	phase := math.Mod(t*bpm/60.0, 1)
	// A short duty cycle reads as a pulse rather than a 50% on/off strobe,
	// which is closer to a heartbeat and easier to watch.
	on := phase < 0.18
	if !on {
		return f
	}
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			f[y][x] = platformhal.LEDGreen
		}
	}
	return f
}
