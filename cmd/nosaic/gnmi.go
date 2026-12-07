package main

import (
	"context"
	"fmt"
	"net"
	"os"
	"os/signal"
	"strconv"
	"syscall"
	"text/tabwriter"
	"time"

	"github.com/salvaged-silicon/nosaic-switch/internal/config"
	gnmid "github.com/salvaged-silicon/nosaic-switch/internal/gnmi"
	nosdclient "github.com/salvaged-silicon/nosaic-switch/internal/nosd/client"
)

// gnmiCmd configures this switch's gNMI export, or runs it.
//
//	nosaic gnmi listen <addr:port>
//	nosaic gnmi tls cert <path> key <path>
//	nosaic gnmi insecure on|off
//	nosaic gnmi run [--interval <seconds>]
//
// listen, tls and insecure only write a setting -- nosaic_gnmi.Supervise, in
// the long-running `run` process, notices it within one reconcile interval
// and starts or stops the listener to match. That is the same shape every
// other knob here has: a CLI command for a human, and a "gnmi ..." line in
// network.conf (apply-network.sh replays it, lacp/mac/lldp-style) for the
// setting to survive a reboot.
func gnmiCmd(args []string) error {
	usage := fmt.Errorf("usage: nosaic gnmi listen <addr:port> | tls cert <path> key <path> | insecure on|off | run [--interval <seconds>]")
	if len(args) == 0 {
		return usage
	}
	switch args[0] {
	case "listen":
		if len(args) != 2 {
			return usage
		}
		if _, _, err := net.SplitHostPort(args[1]); err != nil {
			return fmt.Errorf("%q is not host:port: %w", args[1], err)
		}
		return config.Set("gnmi_listen", &args[1])

	case "tls":
		if len(args) != 5 || args[1] != "cert" || args[3] != "key" {
			return fmt.Errorf("usage: nosaic gnmi tls cert <path> key <path>")
		}
		if err := config.Set("gnmi_tls_cert", &args[2]); err != nil {
			return err
		}
		return config.Set("gnmi_tls_key", &args[4])

	case "insecure":
		if len(args) != 2 || (args[1] != "on" && args[1] != "off") {
			return fmt.Errorf("usage: nosaic gnmi insecure on|off")
		}
		v := strconv.FormatBool(args[1] == "on")
		return config.Set("gnmi_insecure", &v)

	case "run":
		return gnmiRunCmd(args[1:])

	default:
		return usage
	}
}

func gnmiRunCmd(args []string) error {
	interval := 30 * time.Second
	for i := 0; i < len(args); i++ {
		switch args[i] {
		case "--interval":
			if i+1 >= len(args) {
				return fmt.Errorf("--interval needs a number of seconds")
			}
			i++
			n, err := strconv.Atoi(args[i])
			if err != nil || n < 1 {
				return fmt.Errorf("%q is not a number of seconds", args[i])
			}
			interval = time.Duration(n) * time.Second
		default:
			return fmt.Errorf("unknown option %q", args[i])
		}
	}

	c, err := nosdclient.Dial(os.Getenv("NOSD_SOCKET"))
	if err != nil {
		return err
	}
	defer c.Close()

	ctx, cancel := signal.NotifyContext(context.Background(), syscall.SIGINT, syscall.SIGTERM)
	defer cancel()
	return gnmid.Supervise(ctx, c, interval, os.Stdout)
}

func showGNMICmd(w *tabwriter.Writer) error {
	cfg, err := config.Load()
	if err != nil {
		return err
	}
	listen, _ := cfg.Get("gnmi_listen")
	if listen == "" {
		fmt.Fprintln(w, "listen\tnot configured")
		return nil
	}
	fmt.Fprintf(w, "listen\t%s\n", listen)
	if v, _ := cfg.Get("gnmi_insecure"); v == "true" {
		fmt.Fprintln(w, "tls\tno (insecure)")
		return nil
	}
	cert, _ := cfg.Get("gnmi_tls_cert")
	key, _ := cfg.Get("gnmi_tls_key")
	if cert == "" || key == "" {
		fmt.Fprintln(w, "tls\tnot configured; the listener will refuse to start")
		return nil
	}
	fmt.Fprintf(w, "tls\t%s / %s\n", cert, key)
	return nil
}
