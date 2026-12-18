/* SPDX-License-Identifier: Apache-2.0 */

package controller

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"net"
	"net/http"
	"time"
)

type preconditionError struct {
	msg string
}

func (e preconditionError) Error() string { return e.msg }
func (e preconditionError) Unwrap() error { return ErrPrecondition }

// Client talks to a running `nosaic serve` daemon over its Unix control socket.
type Client struct {
	sock string
	http *http.Client
}

// Dial creates a Client targeting sockPath (defaults to DefaultControlSocket).
func Dial(sockPath string) *Client {
	if sockPath == "" {
		sockPath = DefaultControlSocket
	}
	tr := &http.Transport{
		DialContext: func(ctx context.Context, _, _ string) (net.Conn, error) {
			var d net.Dialer
			return d.DialContext(ctx, "unix", sockPath)
		},
	}
	return &Client{
		sock: sockPath,
		http: &http.Client{Transport: tr, Timeout: 30 * time.Second},
	}
}

func (c *Client) do(method, path string, reqBody, respOut any) error {
	var body io.Reader
	if reqBody != nil {
		b, err := json.Marshal(reqBody)
		if err != nil {
			return err
		}
		body = bytes.NewReader(b)
	}
	req, err := http.NewRequest(method, "http://nosaicd"+path, body)
	if err != nil {
		return err
	}
	if reqBody != nil {
		req.Header.Set("Content-Type", "application/json")
	}
	resp, err := c.http.Do(req)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	raw, err := io.ReadAll(resp.Body)
	if err != nil {
		return err
	}
	if resp.StatusCode >= 400 {
		var er struct {
			Error string `json:"error"`
		}
		msg := fmt.Sprintf("nosaicd: HTTP %d: %s", resp.StatusCode, string(bytes.TrimSpace(raw)))
		if json.Unmarshal(raw, &er) == nil && er.Error != "" {
			msg = fmt.Sprintf("nosaicd: %s", er.Error)
		}
		if resp.StatusCode == http.StatusPreconditionFailed {
			return preconditionError{msg: msg}
		}
		return fmt.Errorf("%s", msg)
	}
	if respOut != nil && len(raw) > 0 {
		return json.Unmarshal(raw, respOut)
	}
	return nil
}

func (c *Client) Status() (Status, error) {
	var st Status
	err := c.do(http.MethodGet, "/status", nil, &st)
	return st, err
}

func (c *Client) Running() (ConfigBundle, error) {
	var b ConfigBundle
	err := c.do(http.MethodGet, "/config/running", nil, &b)
	return b, err
}

func (c *Client) Startup() (ConfigBundle, error) {
	var b ConfigBundle
	err := c.do(http.MethodGet, "/config/startup", nil, &b)
	return b, err
}

func (c *Client) Apply(req ApplyRequest) (ApplyResult, error) {
	var res ApplyResult
	err := c.do(http.MethodPost, "/config/apply", req, &res)
	return res, err
}

func (c *Client) Confirm() error {
	return c.do(http.MethodPost, "/config/confirm", nil, nil)
}

func (c *Client) Rollback() error {
	return c.do(http.MethodPost, "/config/rollback", nil, nil)
}

func (c *Client) Save() error {
	return c.do(http.MethodPost, "/config/save", nil, nil)
}
