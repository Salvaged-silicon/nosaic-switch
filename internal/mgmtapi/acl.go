/* SPDX-License-Identifier: Apache-2.0 */

package mgmtapi

import (
	"context"
	"fmt"
	"strings"

	"connectrpc.com/connect"

	"github.com/salvaged-silicon/nosaic-switch/internal/mgmtapi/mgmtv1"
	"github.com/salvaged-silicon/nosaic-switch/internal/nosd/proto"
	"github.com/salvaged-silicon/nosaic-switch/internal/switchapi"
)

type aclListReader interface {
	ACLList() (proto.ACLList, error)
}

// ACLHandler implements mgmtv1connect.ACLServiceHandler against switchapi.
type ACLHandler struct {
	sw switchapi.Switch
}

// NewACLHandler returns an ACLService handler backed by sw.
func NewACLHandler(sw switchapi.Switch) *ACLHandler {
	return &ACLHandler{sw: sw}
}

func (h *ACLHandler) ListACLs(
	_ context.Context,
	_ *connect.Request[mgmtv1.ListACLsRequest],
) (*connect.Response[mgmtv1.ListACLsResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	if lr, ok := h.sw.(aclListReader); ok {
		l, err := lr.ACLList()
		if err != nil {
			return nil, ToConnectError(classifyPortErr(err))
		}
		rules := make([]*mgmtv1.ACLEntry, 0, len(l.Rules))
		for _, r := range l.Rules {
			rules = append(rules, &mgmtv1.ACLEntry{
				Seq:       int32(r.Seq),
				Family:    int32(r.Family),
				Rule:      r.Rule,
				Parsed:    r.Parsed,
				Installed: r.Installed,
				Packets:   r.Packets,
				Error:     r.Error,
			})
		}
		return connect.NewResponse(&mgmtv1.ListACLsResponse{
			Available:  l.Available,
			Total:      int32(l.Total),
			Free:       int32(l.Free),
			Available6: l.Available6,
			Total6:     int32(l.Total6),
			Free6:      int32(l.Free6),
			Rules:      rules,
		}), nil
	}

	entries, err := h.sw.ACLs()
	if err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	caps := h.sw.Capabilities()
	used4, used6 := 0, 0
	rules := make([]*mgmtv1.ACLEntry, 0, len(entries))
	for _, e := range entries {
		// Family is only meaningful when e.Parsed is true; unparsed rules
		// leave family at 0 rather than guessing IPv4/IPv6. Installed rules
		// still count toward headroom regardless of parse status.
		family := 0
		ruleText := e.Text
		if e.Parsed {
			family = e.Rule.Family
			if s := e.Rule.String(); s != "" {
				ruleText = s
			}
		}
		if e.Installed {
			if family == 6 {
				used6++
			} else {
				used4++
			}
		}
		rules = append(rules, &mgmtv1.ACLEntry{
			Seq:       int32(e.Seq),
			Family:    int32(family),
			Rule:      ruleText,
			Parsed:    e.Parsed,
			Installed: e.Installed,
			Packets:   e.Packets,
			Error:     e.Error,
		})
	}
	free4 := caps.ACLEntries - used4
	if free4 < 0 {
		free4 = 0
	}
	free6 := caps.ACL6Entries - used6
	if free6 < 0 {
		free6 = 0
	}
	return connect.NewResponse(&mgmtv1.ListACLsResponse{
		Available:  caps.ACL,
		Total:      int32(caps.ACLEntries),
		Free:       int32(free4),
		Available6: caps.ACL6,
		Total6:     int32(caps.ACL6Entries),
		Free6:      int32(free6),
		Rules:      rules,
	}), nil
}

func (h *ACLHandler) SetACL(
	_ context.Context,
	req *connect.Request[mgmtv1.SetACLRequest],
) (*connect.Response[mgmtv1.SetACLResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	seq := int(req.Msg.GetSeq())
	text := strings.TrimSpace(req.Msg.GetRule())
	rule, err := switchapi.ParseACLRule(seq, text)
	if err != nil {
		return nil, ToConnectError(fmt.Errorf("%v: %w", err, ErrInvalidArgument))
	}
	if err := h.sw.SetACL(rule); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.SetACLResponse{}), nil
}

func (h *ACLHandler) DeleteACL(
	_ context.Context,
	req *connect.Request[mgmtv1.DeleteACLRequest],
) (*connect.Response[mgmtv1.DeleteACLResponse], error) {
	if h.sw == nil {
		return nil, ToConnectError(fmt.Errorf("datapath unavailable: %w", ErrUnavailable))
	}
	seq := int(req.Msg.GetSeq())
	if seq < 1 || seq > switchapi.ACLMaxSeq {
		return nil, ToConnectError(fmt.Errorf("sequence %d is outside 1..%d: %w", seq, switchapi.ACLMaxSeq, ErrInvalidArgument))
	}
	if err := h.sw.DelACL(seq); err != nil {
		return nil, ToConnectError(classifyPortErr(err))
	}
	return connect.NewResponse(&mgmtv1.DeleteACLResponse{}), nil
}
