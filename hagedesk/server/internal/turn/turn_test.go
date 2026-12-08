package turn

import (
	"strings"
	"testing"

	"github.com/hagedesk/hagedesk-server/internal/config"
)

func stunURLs(cfg *config.Config) []string {
	issued := Issue(cfg, "u1", 0)
	for _, server := range issued.ICEServers {
		if len(server.URLs) > 0 && strings.HasPrefix(server.URLs[0], "stun:") {
			return server.URLs
		}
	}
	return nil
}

func TestIssueAdvertisesOwnStunByIPAndName(t *testing.T) {
	cfg := &config.Config{
		PublicIP:   "203.0.113.10",
		TurnDomain: "turn.example.com",
	}
	got := stunURLs(cfg)
	want := []string{"stun:203.0.113.10:3478", "stun:turn.example.com:3478"}
	if len(got) != len(want) {
		t.Fatalf("STUN servers = %v, want %v", got, want)
	}
	for i := range want {
		if got[i] != want[i] {
			t.Fatalf("STUN servers = %v, want %v", got, want)
		}
	}
}

func TestIssueDoesNotRepeatTheHostAsIP(t *testing.T) {
	// Without a TURN domain the host already is the public address.
	cfg := &config.Config{PublicIP: "203.0.113.10"}
	got := stunURLs(cfg)
	if len(got) != 1 || got[0] != "stun:203.0.113.10:3478" {
		t.Fatalf("STUN servers = %v, want the address once", got)
	}
}

func TestIssueAppendsExtraStunServers(t *testing.T) {
	cfg := &config.Config{
		PublicIP:         "203.0.113.10",
		TurnDomain:       "turn.example.com",
		TurnPort:         3479,
		ExtraStunServers: []string{"stun:a.example:3478", "stun:b.example:3478"},
	}
	got := stunURLs(cfg)
	want := []string{"stun:203.0.113.10:3479", "stun:turn.example.com:3479",
		"stun:a.example:3478", "stun:b.example:3478"}
	if strings.Join(got, " ") != strings.Join(want, " ") {
		t.Fatalf("STUN servers = %v, want %v", got, want)
	}
}

func TestIssueKeepsTurnCredentialsOnTheirOwnServer(t *testing.T) {
	cfg := &config.Config{
		PublicIP:         "203.0.113.10",
		TurnDomain:       "turn.example.com",
		TurnSecret:       "secret",
		ExtraStunServers: []string{"stun:a.example:3478"},
	}
	issued := Issue(cfg, "u1", 0)
	if len(issued.ICEServers) != 2 {
		t.Fatalf("got %d ICE servers, want a STUN entry and a TURN entry", len(issued.ICEServers))
	}
	turn := issued.ICEServers[1]
	if turn.Username == "" || turn.Credential == "" {
		t.Fatal("TURN entry lost its credentials")
	}
	for _, url := range turn.URLs {
		if strings.HasPrefix(url, "stun:") {
			t.Fatalf("a STUN URL was merged into the TURN entry: %v", turn.URLs)
		}
	}
}
