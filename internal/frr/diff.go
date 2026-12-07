/* SPDX-License-Identifier: Apache-2.0 */

package frr

import (
	"fmt"
	"strings"
)

// section represents a hierarchical FRR configuration block (e.g.
// `router bgp 65001` containing `address-family l2vpn evpn`).
type section struct {
	header   string     // trimmed block header (empty for root)
	exitCmd  string     // matching exit command ("exit", "exit-vrf", "exit-address-family")
	lines    []string   // direct leaf statements (trimmed) in order
	children []*section // nested sub-blocks in order
}

func isExitToken(s string) bool {
	switch s {
	case "exit", "exit-vrf", "exit-address-family", "end":
		return true
	}
	return false
}

func exitForHeader(h string) string {
	switch {
	case strings.HasPrefix(h, "address-family "):
		return "exit-address-family"
	case strings.HasPrefix(h, "vrf "):
		return "exit-vrf"
	default:
		return "exit"
	}
}

func isBoilerplate(trim string) bool {
	return trim == "" ||
		strings.HasPrefix(trim, "!") ||
		strings.HasPrefix(trim, "Building configuration") ||
		strings.HasPrefix(trim, "Current configuration:") ||
		strings.HasPrefix(trim, "frr version ") ||
		strings.HasPrefix(trim, "frr defaults ") ||
		strings.HasPrefix(trim, "hostname ") ||
		trim == "service integrated-vtysh-config" ||
		trim == "line vty" ||
		trim == "end"
}

func leadingSpaces(s string) int {
	n := 0
	for i := 0; i < len(s); i++ {
		if s[i] == ' ' {
			n++
		} else if s[i] == '\t' {
			n += 4
		} else {
			break
		}
	}
	return n
}

// parseSections parses FRR integrated config into a tree of blocks using
// indentation depth (the exact convention FRR's `show running-config` emits).
func parseSections(text string) *section {
	type frame struct {
		indent int
		sec    *section
	}
	root := &section{}
	stack := []frame{{indent: -1, sec: root}}

	rawLines := strings.Split(text, "\n")
	// Pre-filter non-empty non-comment lines with their indent level so we can
	// look ahead 1 line to tell whether a statement opens a child block.
	type entry struct {
		indent int
		trim   string
	}
	var entries []entry
	for _, r := range rawLines {
		clean := strings.TrimRight(r, " \t\r")
		trim := strings.TrimSpace(clean)
		if isBoilerplate(trim) {
			continue
		}
		if isExitToken(trim) {
			// Keep exit tokens only as structural delimiters with their indent.
			entries = append(entries, entry{indent: leadingSpaces(clean), trim: trim})
			continue
		}
		entries = append(entries, entry{indent: leadingSpaces(clean), trim: trim})
	}

	for i, e := range entries {
		if isExitToken(e.trim) {
			// Pop back to the block whose children live at this indent.
			for len(stack) > 1 && stack[len(stack)-1].indent >= e.indent {
				stack = stack[:len(stack)-1]
			}
			continue
		}

		// Pop frames at equal or greater indentation.
		for len(stack) > 1 && stack[len(stack)-1].indent >= e.indent {
			stack = stack[:len(stack)-1]
		}
		parent := stack[len(stack)-1].sec

		// Does the next non-exit entry have strictly greater indentation, or is
		// this a known block header followed by an explicit exit?
		opensBlock := false
		if i+1 < len(entries) && entries[i+1].indent > e.indent {
			opensBlock = true
		} else if isKnownBlockHeader(e.trim) {
			opensBlock = true
		}

		if opensBlock {
			child := parent.findChild(e.trim)
			if child == nil {
				child = &section{header: e.trim, exitCmd: exitForHeader(e.trim)}
				parent.children = append(parent.children, child)
			}
			stack = append(stack, frame{indent: e.indent, sec: child})
		} else {
			parent.lines = append(parent.lines, e.trim)
		}
	}
	return root
}

func isKnownBlockHeader(h string) bool {
	prefixes := []string{
		"router ",
		"vrf ",
		"address-family ",
		"route-map ",
		"interface ",
		"profile ",
	}
	if h == "bfd" {
		return true
	}
	for _, p := range prefixes {
		if strings.HasPrefix(h, p) {
			return true
		}
	}
	return false
}

func (s *section) findChild(header string) *section {
	for _, c := range s.children {
		if c.header == header {
			return c
		}
	}
	return nil
}

func negateLine(line string) string {
	if strings.HasPrefix(line, "no ") {
		return strings.TrimPrefix(line, "no ")
	}
	return "no " + line
}

// ReloadPlan computes the minimal ordered list of vtysh configuration lines
// needed to transition FRR from running to target hitlessly (without restarting
// daemons or bouncing unchanged BGP/EVPN sessions).
func ReloadPlan(running, target string) []string {
	rRoot := parseSections(running)
	tRoot := parseSections(target)
	var cmds []string
	diffSection(rRoot, tRoot, nil, &cmds)
	return cmds
}

func diffSection(cur, want *section, path []*section, out *[]string) {
	// 1. Removed leaf lines in this section.
	wantLines := map[string]bool{}
	if want != nil {
		for _, l := range want.lines {
			wantLines[l] = true
		}
	}
	var removals []string
	if cur != nil {
		for _, l := range cur.lines {
			if !wantLines[l] {
				removals = append(removals, negateLine(l))
			}
		}
	}

	// 2. Added leaf lines in this section.
	curLines := map[string]bool{}
	if cur != nil {
		for _, l := range cur.lines {
			curLines[l] = true
		}
	}
	var additions []string
	if want != nil {
		for _, l := range want.lines {
			if !curLines[l] {
				additions = append(additions, l)
			}
		}
	}

	// 3. Removed child blocks (emit `no <header>` inside current context;
	// delete dependent VRF BGP instances before default BGP instance).
	var removedBlocks []string
	if cur != nil {
		var vrfBGPs, other []string
		for _, c := range cur.children {
			if want == nil || want.findChild(c.header) == nil {
				cmd := negateLine(c.header)
				if strings.HasPrefix(c.header, "router bgp ") && strings.Contains(c.header, " vrf ") {
					vrfBGPs = append(vrfBGPs, cmd)
				} else {
					other = append(other, cmd)
				}
			}
		}
		removedBlocks = append(vrfBGPs, other...)
	}

	if len(removals) > 0 || len(additions) > 0 || len(removedBlocks) > 0 {
		enterPath(path, out)
		*out = append(*out, removals...)
		*out = append(*out, removedBlocks...)
		*out = append(*out, additions...)
		exitPath(path, out)
	}

	// 4. Recurse into child blocks present in target (new or modified).
	if want != nil {
		for _, wc := range want.children {
			var cc *section
			if cur != nil {
				cc = cur.findChild(wc.header)
			}
			childPath := append(append([]*section(nil), path...), wc)
			if cc == nil {
				// Entirely new block: emit its header, lines, and sub-blocks cleanly.
				emitNewSection(wc, path, out)
			} else {
				diffSection(cc, wc, childPath, out)
			}
		}
	}
}

func emitNewSection(s *section, parentPath []*section, out *[]string) {
	enterPath(parentPath, out)
	emitSectionBody(s, out)
	exitPath(parentPath, out)
}

func emitSectionBody(s *section, out *[]string) {
	*out = append(*out, s.header)
	*out = append(*out, s.lines...)
	for _, c := range s.children {
		emitSectionBody(c, out)
	}
	*out = append(*out, s.exitCmd)
}

func enterPath(path []*section, out *[]string) {
	for _, p := range path {
		*out = append(*out, p.header)
	}
}

func exitPath(path []*section, out *[]string) {
	for i := len(path) - 1; i >= 0; i-- {
		*out = append(*out, path[i].exitCmd)
	}
}

// ApplyHitless diffs FRR's running config against target and applies only the
// minimal delta via vtysh. Returns the applied commands (empty if already
// converged).
func ApplyHitless(target string) ([]string, error) {
	running, err := RunningConfig()
	if err != nil {
		return nil, fmt.Errorf("read FRR running config: %w", err)
	}
	plan := ReloadPlan(running, target)
	if len(plan) == 0 {
		return nil, nil
	}
	if err := Configure(plan...); err != nil {
		return plan, err
	}
	return plan, nil
}
