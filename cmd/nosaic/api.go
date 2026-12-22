/* SPDX-License-Identifier: Apache-2.0 */

package main

import (
	"context"
	"errors"
	"fmt"
	"net"
	"net/http"
	"os"
	"os/signal"
	"path/filepath"
	"strconv"
	"syscall"
	"text/tabwriter"
	"time"

	"github.com/salvaged-silicon/nosaic-switch/internal/board"
	"github.com/salvaged-silicon/nosaic-switch/internal/config"
	"github.com/salvaged-silicon/nosaic-switch/internal/controller"
	"github.com/salvaged-silicon/nosaic-switch/internal/health"
	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi"
	nosdclient "github.com/salvaged-silicon/nosaic-switch/internal/nosd/client"
	"github.com/salvaged-silicon/nosaic-switch/internal/platformhal"
)

func apiSiteDir() string {
	if d := os.Getenv("NOSAIC_SITE_DIR"); d != "" {
		return d
	}
	return config.SiteDir
}

func apiTokensPath() string {
	if p := os.Getenv("NOSAIC_API_TOKENS"); p != "" {
		return p
	}
	return mgmtapi.DefaultTokensPath
}

func apiSetConfig(name string, value *string) error {
	if d := os.Getenv("NOSAIC_SITE_DIR"); d != "" {
		return config.SetIn(d, name, value)
	}
	return config.Set(name, value)
}

// apiCmd configures this switch's Connect-RPC management API, manages bearer
// tokens, or runs the supervised API listener.
//
//	nosaic api listen <addr:port> | off
//	nosaic api vrf <name> | none
//	nosaic api tls cert <path> key <path>
//	nosaic api tls client-ca <path> | none
//	nosaic api insecure on|off
//	nosaic api token add <name> [role viewer|admin]
//	nosaic api token del <name>
//	nosaic api token list
//	nosaic api run [--interval <seconds>] [--tokens <path>] [--site-dir <dir>]
func apiCmd(args []string) error {
	usage := fmt.Errorf("usage: nosaic api listen <addr:port>|off | vrf <name>|none | " +
		"tls cert <path> key <path> | tls client-ca <path>|none | insecure on|off | " +
		"token add|del|list ... | run [--interval <seconds>]")
	if len(args) == 0 {
		return usage
	}
	switch args[0] {
	case "listen":
		if len(args) != 2 {
			return fmt.Errorf("usage: nosaic api listen <addr:port>|off")
		}
		if args[1] == "off" || args[1] == "none" {
			return apiSetConfig("api_listen", nil)
		}
		if _, _, err := net.SplitHostPort(args[1]); err != nil {
			return fmt.Errorf("%q is not host:port: %w", args[1], err)
		}
		return apiSetConfig("api_listen", &args[1])

	case "vrf":
		if len(args) != 2 {
			return fmt.Errorf("usage: nosaic api vrf <name>|none")
		}
		if args[1] == "none" || args[1] == "off" {
			return apiSetConfig("api_vrf", nil)
		}
		return apiSetConfig("api_vrf", &args[1])

	case "tls":
		if len(args) == 5 && args[1] == "cert" && args[3] == "key" {
			if err := apiSetConfig("api_tls_cert", &args[2]); err != nil {
				return err
			}
			return apiSetConfig("api_tls_key", &args[4])
		}
		if len(args) == 3 && args[1] == "client-ca" {
			if args[2] == "none" || args[2] == "off" {
				return apiSetConfig("api_tls_client_ca", nil)
			}
			return apiSetConfig("api_tls_client_ca", &args[2])
		}
		return fmt.Errorf("usage: nosaic api tls cert <path> key <path> | client-ca <path>|none")

	case "insecure":
		if len(args) != 2 || (args[1] != "on" && args[1] != "off") {
			return fmt.Errorf("usage: nosaic api insecure on|off")
		}
		v := strconv.FormatBool(args[1] == "on")
		return apiSetConfig("api_insecure", &v)

	case "token":
		return apiTokenCmd(args[1:])

	case "run":
		return apiRunCmd(args[1:])

	default:
		return usage
	}
}

func apiTokenCmd(args []string) error {
	usage := fmt.Errorf("usage: nosaic api token add <name> [role viewer|admin] | del <name> | list")
	if len(args) == 0 {
		return usage
	}
	store := mgmtapi.NewTokenStore(apiTokensPath())
	switch args[0] {
	case "add":
		if len(args) != 2 && !(len(args) == 4 && args[2] == "role") {
			return fmt.Errorf("usage: nosaic api token add <name> [role viewer|admin]")
		}
		role := mgmtapi.RoleAdmin
		if len(args) == 4 {
			role = mgmtapi.Role(args[3])
		}
		plaintext, info, err := store.Add(args[1], role)
		if err != nil {
			return err
		}
		fmt.Printf("token %s (%s): %s\n", info.Name, info.Role, plaintext)
		fmt.Println("save this token now; only its salted hash is stored on disk")
		return nil

	case "del":
		if len(args) != 2 {
			return fmt.Errorf("usage: nosaic api token del <name>")
		}
		return store.Delete(args[1])

	case "list":
		if len(args) != 1 {
			return fmt.Errorf("usage: nosaic api token list")
		}
		infos, err := store.List()
		if err != nil {
			return err
		}
		if len(infos) == 0 {
			fmt.Println("no API tokens configured")
			return nil
		}
		w := tabwriter.NewWriter(os.Stdout, 0, 0, 2, ' ', 0)
		fmt.Fprintln(w, "NAME\tROLE\tCREATED")
		for _, info := range infos {
			fmt.Fprintf(w, "%s\t%s\t%s\n", info.Name, info.Role, info.CreatedAt.UTC().Format(time.RFC3339))
		}
		return w.Flush()

	default:
		return usage
	}
}

func apiRunCmd(args []string) error {
	interval := 30 * time.Second
	siteDir := apiSiteDir()
	tokensPath := apiTokensPath()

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
		case "--site-dir":
			if i+1 >= len(args) {
				return fmt.Errorf("--site-dir needs a directory path")
			}
			i++
			siteDir = args[i]
		case "--tokens":
			if i+1 >= len(args) {
				return fmt.Errorf("--tokens needs a file path")
			}
			i++
			tokensPath = args[i]
		default:
			return fmt.Errorf("unknown option %q", args[i])
		}
	}

	sw, err := nosdclient.Dial(os.Getenv("NOSD_SOCKET"))
	if err != nil {
		return err
	}
	defer sw.Close()

	ctl := controller.Dial(controlSocketPath())
	build := func(s mgmtapi.Settings, tokens *mgmtapi.TokenStore) http.Handler {
		srv := mgmtapi.NewServer(mgmtapi.AuthConfig{
			Tokens:    tokens,
			AllowMTLS: s.ClientCAPath != "",
			Insecure:  s.Insecure,
		})
		mgmtapi.RegisterPhase1(srv, mgmtapi.Phase1Deps{
			System: mgmtapi.SystemDeps{
				Switch:           sw,
				ControllerStatus: ctl.Status,
			},
			Config: mgmtapi.ConfigDeps{
				LoadConfig: func() (*config.Config, error) {
					return config.LoadFrom(config.ImageDir, siteDir)
				},
				SetSetting: func(name string, value *string) error {
					if siteDir != config.SiteDir {
						return config.SetIn(siteDir, name, value)
					}
					return config.Set(name, value)
				},
				Controller:         ctl,
				StartupNetworkPath: filepath.Join(siteDir, networkConfName),
				StartupFRRPath:     filepath.Join(siteDir, "frr.conf"),
				Log:                os.Stdout,
			},
			Upgrade: mgmtapi.UpgradeDeps{
				HealthCheck: func() error {
					if _, err := health.Check(sw, os.Stdout); err != nil {
						return err
					}
					return health.CheckController(controlSocketPath(), os.Stdout)
				},
			},
			Platform: mgmtapi.PlatformDeps{
				OpenHAL: openAPIPlatformHAL,
			},
		})
		return srv.Handler()
	}

	ctx, cancel := signal.NotifyContext(context.Background(), syscall.SIGINT, syscall.SIGTERM)
	defer cancel()
	return mgmtapi.SuperviseFrom(ctx, config.ImageDir, siteDir, tokensPath, build, interval, os.Stdout)
}

// openAPIPlatformHAL opens the running board's platform HAL for PlatformService.
// Only an absent /etc/nosaic/board.yml (off-switch runs) or a board declaring
// no platform_hal.driver (wrapped by platformhal.Open) maps to ErrUnsupported;
// corrupt board metadata and real PCI/I2C/SMBus errors propagate untouched.
func openAPIPlatformHAL() (platformhal.HAL, func() error, error) {
	b, err := board.Load(installedBoardFile)
	if err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return nil, nil, fmt.Errorf("no installed board file %s: %w", installedBoardFile, platformhal.ErrUnsupported)
		}
		return nil, nil, fmt.Errorf("loading %s: %w", installedBoardFile, err)
	}
	hal, _, err := openFor(b)
	if err != nil {
		return nil, nil, err
	}
	var closeFn func() error
	if c, ok := hal.(interface{ Close() error }); ok {
		closeFn = c.Close
	}
	return hal, closeFn, nil
}

func showAPICmd(w *tabwriter.Writer) error {
	s, err := mgmtapi.LoadSettingsFrom(config.ImageDir, apiSiteDir(), apiTokensPath())
	if err != nil {
		return err
	}
	if s.Listen == "" {
		fmt.Fprintln(w, "listen\tnot configured")
		return nil
	}
	fmt.Fprintf(w, "listen\t%s\n", s.Listen)
	if s.VRF != "" {
		fmt.Fprintf(w, "vrf\t%s\n", s.VRF)
	} else {
		fmt.Fprintln(w, "vrf\tdefault")
	}

	store := mgmtapi.NewTokenStore(s.TokensPath)
	tokens, tokErr := store.List()
	if s.Insecure {
		fmt.Fprintln(w, "tls\tno (insecure)")
	} else if s.CertPath == "" || s.KeyPath == "" {
		fmt.Fprintln(w, "tls\tnot configured; the listener will refuse to start")
	} else {
		fmt.Fprintf(w, "tls\t%s / %s\n", s.CertPath, s.KeyPath)
	}
	if s.ClientCAPath != "" {
		fmt.Fprintf(w, "mtls\t%s\n", s.ClientCAPath)
	} else {
		fmt.Fprintln(w, "mtls\tnot configured")
	}
	if tokErr != nil {
		fmt.Fprintf(w, "tokens\terror reading %s: %v\n", s.TokensPath, tokErr)
	} else if len(tokens) == 0 {
		if !s.Insecure && s.ClientCAPath == "" {
			fmt.Fprintln(w, "tokens\t0 configured; the listener will refuse to start")
		} else {
			fmt.Fprintln(w, "tokens\t0 configured")
		}
	} else {
		admins, viewers := 0, 0
		for _, tok := range tokens {
			if tok.Role == mgmtapi.RoleViewer {
				viewers++
			} else {
				admins++
			}
		}
		fmt.Fprintf(w, "tokens\t%d configured (%d admin, %d viewer)\n", len(tokens), admins, viewers)
	}
	return nil
}
