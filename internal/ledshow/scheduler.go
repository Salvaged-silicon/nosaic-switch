package ledshow

import (
	"context"
	"time"
)

// Render hands one frame to whatever actually lights the panel -- a single
// board's port-LED driver, or a fan-out to several.
type Render func(Frame) error

// Run drives a pattern against epoch-anchored wall-clock time until ctx is
// done, calling render once per tick.
//
// # Why every tick re-anchors to the epoch instead of accumulating
//
// t is computed as time.Since(epoch) on every tick, not as (tick count) *
// (1/fps). Accumulating ticks drifts: two processes each free-running their
// own ticker fall out of step with each other over a run lasting any real
// length, by however much their tickers' actual intervals differ from the
// requested one. Deriving t from the wall clock every time means both
// processes track the same epoch-relative time to within their clock
// skew (sub-millisecond on an NTP-synced LAN), however their own tickers
// jitter -- a dropped or late tick costs one frame, not a growing lag.
func Run(ctx context.Context, epoch time.Time, fps float64, p Pattern, w, h int, render Render) error {
	if fps <= 0 {
		fps = 10
	}
	interval := time.Duration(float64(time.Second) / fps)
	t := time.NewTicker(interval)
	defer t.Stop()

	tick := func() error {
		elapsed := time.Since(epoch).Seconds()
		return render(p(w, h, elapsed))
	}
	if err := tick(); err != nil {
		return err
	}
	for {
		select {
		case <-ctx.Done():
			return nil
		case <-t.C:
			if err := tick(); err != nil {
				return err
			}
		}
	}
}
