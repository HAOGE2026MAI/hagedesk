package config

import (
	"strings"
	"testing"
)

func TestParseExtraStunDefaults(t *testing.T) {
	got := ParseExtraStun("stun:stun.chat.bilibili.com:3478, stun:stun.hitv.com:3478")
	if strings.Join(got, " ") != "stun:stun.chat.bilibili.com:3478 stun:stun.hitv.com:3478" {
		t.Fatalf("ParseExtraStun = %v", got)
	}
}

func TestDefaultExtraStunAdvertisesDistinctHosts(t *testing.T) {
	if len(ParseExtraStun(strings.Join(DefaultExtraStun, ","))) != 2 {
		t.Fatalf("the default extra STUN list must stay valid: %v", DefaultExtraStun)
	}
}

func TestParseExtraStunDisabled(t *testing.T) {
	for _, raw := range []string{"", " ", "none", ",,none"} {
		if got := ParseExtraStun(raw); len(got) != 0 {
			t.Errorf("ParseExtraStun(%q) = %v, want none", raw, got)
		}
	}
}

func TestParseExtraStunDropsUnusableEntries(t *testing.T) {
	raw := "turn:turn.example:3478,stuns:tls.example:3478,stun:,stun:two words:3478," +
		"stun:ok.example:3478,stun:ok.example:3478,stun:" + strings.Repeat("x", 200)
	got := ParseExtraStun(raw)
	if len(got) != 1 || got[0] != "stun:ok.example:3478" {
		t.Fatalf("ParseExtraStun = %v, want only the valid entry", got)
	}
}

func TestParseExtraStunCapsTheList(t *testing.T) {
	var raw strings.Builder
	for i := 0; i < 8; i++ {
		if i > 0 {
			raw.WriteByte(',')
		}
		raw.WriteString("stun:host")
		raw.WriteString(string(rune('a'+i)))
		raw.WriteString(":3478")
	}
	if got := ParseExtraStun(raw.String()); len(got) != maxExtraStunServers {
		t.Fatalf("got %d extra servers, want %d", len(got), maxExtraStunServers)
	}
}
