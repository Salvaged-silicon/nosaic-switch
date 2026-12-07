package client

import (
	"bufio"
	"encoding/json"
	"net"
	"path/filepath"
	"sync"
	"testing"

	"github.com/salvaged-silicon/nosaic-switch/internal/nosd/proto"
)

// A real nosd restart looks like this from the client's side: the first
// connection dies without answering, and a fresh one is there to accept the
// retry -- the thing that broke in the field was Dial once, hold that
// connection for the life of a long-running process (internal/gnmi's "gnmi
// run"), and never notice nosd came back.
func TestCallRetriesAfterConnectionDies(t *testing.T) {
	path := filepath.Join(t.TempDir(), "nosd.sock")
	ln, err := net.Listen("unix", path)
	if err != nil {
		t.Fatal(err)
	}
	defer ln.Close()

	go func() {
		// First connection: read the request, then vanish without a
		// response -- the shape of nosd dying mid-request.
		c1, err := ln.Accept()
		if err != nil {
			return
		}
		bufio.NewReader(c1).ReadString('\n')
		c1.Close()

		// Second connection: the retry's redial. Answer it properly.
		c2, err := ln.Accept()
		if err != nil {
			return
		}
		defer c2.Close()
		line, err := bufio.NewReader(c2).ReadString('\n')
		if err != nil {
			return
		}
		var req proto.Request
		if err := json.Unmarshal([]byte(line), &req); err != nil {
			return
		}
		resp := proto.Response{OK: true, Result: json.RawMessage(`{"MaxPorts":4}`)}
		json.NewEncoder(c2).Encode(resp)
	}()

	cl, err := Dial(path)
	if err != nil {
		t.Fatal(err)
	}
	defer cl.Close()

	caps := cl.Capabilities()
	if caps.MaxPorts != 4 {
		t.Fatalf("Capabilities() = %+v, want MaxPorts 4 (the retried call's answer)", caps)
	}
}

// internal/gnmi's Supervise fans one Subscribe's paths out across a goroutine
// per subscription, all sharing one Client -- exactly the shape that corrupts
// a one-request-at-a-time wire protocol if calls are not serialised.
func TestCallIsSafeForConcurrentUse(t *testing.T) {
	path := filepath.Join(t.TempDir(), "nosd.sock")
	ln, err := net.Listen("unix", path)
	if err != nil {
		t.Fatal(err)
	}
	defer ln.Close()

	go func() {
		c, err := ln.Accept()
		if err != nil {
			return
		}
		defer c.Close()
		r := bufio.NewReader(c)
		enc := json.NewEncoder(c)
		for {
			line, err := r.ReadString('\n')
			if err != nil {
				return
			}
			var req proto.Request
			if err := json.Unmarshal([]byte(line), &req); err != nil {
				return
			}
			_ = enc.Encode(proto.Response{OK: true, Result: json.RawMessage(`{"MaxPorts":4}`)})
		}
	}()

	cl, err := Dial(path)
	if err != nil {
		t.Fatal(err)
	}
	defer cl.Close()

	var wg sync.WaitGroup
	for i := 0; i < 20; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			if caps := cl.Capabilities(); caps.MaxPorts != 4 {
				t.Errorf("Capabilities() = %+v, want MaxPorts 4", caps)
			}
		}()
	}
	wg.Wait()
}
