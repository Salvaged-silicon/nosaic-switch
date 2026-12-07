/* SPDX-License-Identifier: Apache-2.0 */

package main

import (
	"context"
	"flag"
	"fmt"
	"io"
	"os"
	"os/signal"
	"syscall"
	"time"

	"github.com/salvaged-silicon/nosaic-switch/internal/controller"
	nosdclient "github.com/salvaged-silicon/nosaic-switch/internal/nosd/client"
)

func serveCmd(args []string) error {
	fs := flag.NewFlagSet("serve", flag.ContinueOnError)
	confPath := fs.String("config", "", "network.conf path (default: /mnt/data/config/network.conf, fallback /etc/nosaic/network.conf)")
	sockPath := fs.String("socket", os.Getenv("NOSD_SOCKET"), "nosd control socket path")
	pollEvery := fs.Duration("poll", 5*time.Second, "interval to check for nosd restarts")
	once := fs.Bool("once", false, "reconcile once and exit")
	if err := fs.Parse(args); err != nil {
		return err
	}

	cfgFile := *confPath
	if cfgFile == "" {
		if _, err := os.Stat(savedNetworkConfPath()); err == nil {
			cfgFile = savedNetworkConfPath()
		} else if _, err := os.Stat("/etc/nosaic/network.conf"); err == nil {
			cfgFile = "/etc/nosaic/network.conf"
		}
	}

	ctrl := controller.New(controller.Options{
		ConfigPath: cfgFile,
		DialSwitch: func() (controller.SwitchClient, io.Closer, error) {
			c, err := nosdclient.Dial(*sockPath)
			if err != nil {
				return nil, nil, err
			}
			return c, c, nil
		},
		PollEvery: *pollEvery,
		Log:       os.Stdout,
	})

	ctx, stop := signal.NotifyContext(context.Background(), syscall.SIGINT, syscall.SIGTERM)
	defer stop()

	if *once {
		if cfgFile != "" {
			if err := ctrl.LoadFromDisk(); err != nil && !os.IsNotExist(err) {
				return fmt.Errorf("load %s: %w", cfgFile, err)
			}
		}
		return ctrl.ReconcileOnce(ctx)
	}

	fmt.Printf("nosaic serve: watching %s (poll %s)\n", cfgFile, pollEvery.String())
	return ctrl.Run(ctx)
}
