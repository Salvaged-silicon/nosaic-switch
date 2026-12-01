package ledshow

import (
	"context"
	"testing"
	"time"

	"github.com/salvaged-silicon/nosaic-switch/internal/platformhal"
)

const (
	testW = 52
	testH = 4
)

func TestPatternsProduceCorrectlyShapedFrames(t *testing.T) {
	for name, p := range Registry {
		for _, tt := range []float64{-5, 0, 0.001, 1.234, 60, 3600} {
			f := p(testW, testH, tt)
			if len(f) != testH {
				t.Fatalf("%s at t=%v: %d rows, want %d", name, tt, len(f), testH)
			}
			for y, row := range f {
				if len(row) != testW {
					t.Fatalf("%s at t=%v: row %d has %d cols, want %d", name, tt, y, len(row), testW)
				}
			}
		}
	}
}

func TestPatternsAreDeterministic(t *testing.T) {
	for name, p := range Registry {
		a := p(testW, testH, 12.345)
		b := p(testW, testH, 12.345)
		for y := range a {
			for x := range a[y] {
				if a[y][x] != b[y][x] {
					t.Fatalf("%s: not deterministic at (%d,%d): %v vs %v", name, x, y, a[y][x], b[y][x])
				}
			}
		}
	}
}

func TestPatternsBeforeEpochAreBlank(t *testing.T) {
	for name, p := range Registry {
		f := p(testW, testH, -1)
		for y := range f {
			for x := range f[y] {
				if f[y][x] != platformhal.LEDOff {
					t.Fatalf("%s: lit at (%d,%d) before epoch (t<0)", name, x, y)
				}
			}
		}
	}
}

func TestPatternsHandleDegenerateSizes(t *testing.T) {
	for name, p := range Registry {
		for _, sz := range [][2]int{{0, 0}, {1, 1}, {0, 4}, {4, 0}} {
			func() {
				defer func() {
					if r := recover(); r != nil {
						t.Fatalf("%s at %dx%d: panicked: %v", name, sz[0], sz[1], r)
					}
				}()
				p(sz[0], sz[1], 5)
			}()
		}
	}
}

func TestLifeReseedsRatherThanStayingDark(t *testing.T) {
	// A long run should not end up permanently blank: if the board dies out,
	// Life reseeds. Sample across a wide span of generations and require at
	// least some lit cells somewhere in most samples.
	lit := 0
	const samples = 40
	for i := 0; i < samples; i++ {
		f := Life(16, 10, float64(i)*5*lifeGenSeconds)
		for _, row := range f {
			for _, s := range row {
				if s != platformhal.LEDOff {
					lit++
					break
				}
			}
		}
	}
	if lit < samples/2 {
		t.Fatalf("Life looks mostly dark across %d samples (%d had any lit cell); "+
			"reseed-on-stasis may not be triggering", samples, lit)
	}
}

func TestRunRendersAtLeastOneFrameImmediately(t *testing.T) {
	calls := 0
	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	go func() {
		done <- Run(ctx, time.Now(), 20, Pulse, 4, 1, func(f Frame) error {
			calls++
			if calls >= 3 {
				cancel()
			}
			return nil
		})
	}()
	select {
	case err := <-done:
		if err != nil {
			t.Fatalf("Run returned error: %v", err)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("Run did not stop after cancel")
	}
	if calls < 3 {
		t.Fatalf("render called %d times, want at least 3", calls)
	}
}

func TestRunStopsOnContextDone(t *testing.T) {
	ctx, cancel := context.WithTimeout(context.Background(), 50*time.Millisecond)
	defer cancel()
	start := time.Now()
	err := Run(ctx, time.Now(), 100, Chase, 4, 1, func(Frame) error { return nil })
	if err != nil {
		t.Fatalf("Run returned error: %v", err)
	}
	if time.Since(start) > time.Second {
		t.Fatalf("Run took %v to stop after a 50ms context timeout", time.Since(start))
	}
}
