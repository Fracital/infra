package proxygate

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"io"
	"net/http"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

type roundTripFunc func(*http.Request) (*http.Response, error)

func (f roundTripFunc) RoundTrip(r *http.Request) (*http.Response, error) {
	return f(r)
}

func jsonResponse(status int, v any) *http.Response {
	b, _ := json.Marshal(v)
	return &http.Response{
		StatusCode: status,
		Header:     http.Header{"Content-Type": []string{"application/json"}},
		Body:       io.NopCloser(bytes.NewReader(b)),
	}
}

func testConfig(t *testing.T, ttl int) *Config {
	t.Helper()
	cfg := &Config{
		APIBaseURL:       "https://estrohelp.invalid",
		TokenEnv:         "TEST_ESTRO_TOKEN",
		SOCKS5Host:       "127.0.0.1",
		SOCKS5Port:       1080,
		AllowedCountries: []string{"us", "nl"},
		CacheTTLSeconds:  ttl,
		CacheFile:        filepath.Join(t.TempDir(), "grants.json"),
	}
	if err := cfg.NormalizeAndValidate(); err != nil {
		t.Fatalf("NormalizeAndValidate: %v", err)
	}
	return cfg
}

func TestDomainMatches(t *testing.T) {
	cases := []struct {
		grant string
		query string
		want  bool
	}{
		{"example.com", "example.com", true},
		{"example.com", "EXAMPLE.COM.", true},
		{"Example.Com.", "sub.example.com", true},
		{"example.com", "a.b.example.com", true},
		{"sub.example.com", "example.com", false},
		{"sub.example.com", "sub.example.com", true},
		{"sub.example.com", "deep.sub.example.com", true},
		{"example.com", "notexample.com", false},
		{"example.com", "example.com.other.org", false},
		{"*.example.com", "sub.example.com", true},
		{"*.example.com", "example.com", false},
		{"com", "example.com", false},
		{"com", "com", true},
		{"example.com", "*.example.com", false},
		{"", "example.com", false},
		{"example.com", "", false},
	}
	for _, tc := range cases {
		if got := DomainMatches(tc.grant, tc.query); got != tc.want {
			t.Errorf("DomainMatches(%q, %q) = %v, want %v", tc.grant, tc.query, got, tc.want)
		}
	}
}

func TestFailClosedWhenAPIUnreachable(t *testing.T) {
	cfg := testConfig(t, 300)
	now := time.Date(2026, 12, 19, 20, 0, 0, 0, time.UTC)

	g := &Gate{
		Config:    cfg,
		CachePath: cfg.CacheFile,
		Now:       func() time.Time { return now },
		Getenv:    func(k string) string { return "estro_test_token" },
		HTTPClient: &http.Client{
			Transport: roundTripFunc(func(r *http.Request) (*http.Response, error) {
				return nil, errors.New("connection refused")
			}),
		},
	}

	res, err := g.Check(context.Background(), "example.com")
	if err == nil {
		t.Fatalf("expected error on unreachable API with no cache, got res=%+v", res)
	}
}

func TestFailClosedWhenTokenMissing(t *testing.T) {
	cfg := testConfig(t, 300)
	g := &Gate{
		Config:    cfg,
		CachePath: cfg.CacheFile,
		Now:       func() time.Time { return time.Date(2026, 12, 19, 20, 0, 0, 0, time.UTC) },
		Getenv:    func(k string) string { return "" },
		HTTPClient: &http.Client{
			Transport: roundTripFunc(func(r *http.Request) (*http.Response, error) {
				t.Fatal("HTTP request should not be made without token")
				return nil, nil
			}),
		},
	}

	if _, err := g.Check(context.Background(), "example.com"); err == nil {
		t.Fatal("expected error when token env var is empty")
	}
}

func TestCacheHitAndTTLExpiry(t *testing.T) {
	cfg := testConfig(t, 60)
	now := time.Date(2026, 12, 19, 20, 0, 0, 0, time.UTC)
	windowEnd := now.Add(2 * time.Hour)

	calls := 0
	failNext := false
	g := &Gate{
		Config:    cfg,
		CachePath: cfg.CacheFile,
		Now:       func() time.Time { return now },
		Getenv:    func(k string) string { return "estro_test_token" },
		HTTPClient: &http.Client{
			Transport: roundTripFunc(func(r *http.Request) (*http.Response, error) {
				calls++
				if got := r.Header.Get("Authorization"); got != "Bearer estro_test_token" {
					t.Errorf("Authorization header = %q, want Bearer estro_test_token", got)
				}
				if failNext {
					return nil, errors.New("network down")
				}
				return jsonResponse(200, CheckResult{
					Authorized:   true,
					Domain:       "sub.example.com",
					GrantID:      7,
					TargetDomain: "example.com",
					ApproverName: "Alice",
					WindowEnd:    &windowEnd,
				}), nil
			}),
		},
	}

	// First check hits API and populates cache.
	res, err := g.Check(context.Background(), "SUB.EXAMPLE.COM.")
	if err != nil || !res.Authorized || res.FromCache {
		t.Fatalf("first check: res=%+v err=%v", res, err)
	}
	if calls != 1 {
		t.Fatalf("expected 1 API call, got %d", calls)
	}

	// Within TTL: served from cache even if API is down.
	failNext = true
	now = now.Add(30 * time.Second)
	res, err = g.Check(context.Background(), "sub.example.com")
	if err != nil || !res.Authorized || !res.FromCache {
		t.Fatalf("cached check within TTL: res=%+v err=%v", res, err)
	}
	if calls != 1 {
		t.Fatalf("expected still 1 API call during TTL, got %d", calls)
	}

	// Past TTL and API is unreachable: must fail closed.
	now = now.Add(31 * time.Second)
	if _, err := g.Check(context.Background(), "sub.example.com"); err == nil {
		t.Fatal("expected fail-closed error after cache TTL expired and API unreachable")
	}
	if calls != 2 {
		t.Fatalf("expected 2 API calls after TTL expiry, got %d", calls)
	}
}

func TestCachedGrantWithExpiredWindowDenied(t *testing.T) {
	cfg := testConfig(t, 3600) // 1 hour cache TTL
	now := time.Date(2026, 12, 19, 20, 0, 0, 0, time.UTC)
	windowEnd := now.Add(5 * time.Minute) // grant expires in 5 minutes

	calls := 0
	g := &Gate{
		Config:    cfg,
		CachePath: cfg.CacheFile,
		Now:       func() time.Time { return now },
		Getenv:    func(k string) string { return "estro_test_token" },
		HTTPClient: &http.Client{
			Transport: roundTripFunc(func(r *http.Request) (*http.Response, error) {
				calls++
				return jsonResponse(200, CheckResult{
					Authorized:   true,
					Domain:       "example.com",
					GrantID:      9,
					TargetDomain: "example.com",
					WindowEnd:    &windowEnd,
				}), nil
			}),
		},
	}

	res, err := g.Check(context.Background(), "example.com")
	if err != nil || !res.Authorized {
		t.Fatalf("initial check before window_end: res=%+v err=%v", res, err)
	}

	// Advance past window_end, but still well within cache TTL.
	now = now.Add(10 * time.Minute)
	res, err = g.Check(context.Background(), "example.com")
	if err != nil {
		t.Fatalf("unexpected error on expired cached grant: %v", err)
	}
	if res.Authorized {
		t.Fatalf("expected cached grant past window_end to be denied, got %+v", res)
	}
	if calls != 1 {
		t.Fatalf("expected 1 API call, got %d", calls)
	}
}

func TestRefreshCacheCoversSubdomainAndRespectsWindowExpiry(t *testing.T) {
	cfg := testConfig(t, 3600)
	now := time.Date(2026, 12, 19, 20, 0, 0, 0, time.UTC)

	g := &Gate{
		Config:    cfg,
		CachePath: cfg.CacheFile,
		Now:       func() time.Time { return now },
		Getenv:    func(k string) string { return "estro_test_token" },
		HTTPClient: &http.Client{
			Transport: roundTripFunc(func(r *http.Request) (*http.Response, error) {
				if r.URL.Path != "/api/account/authorizations" {
					t.Fatalf("unexpected path %s", r.URL.Path)
				}
				return jsonResponse(200, map[string]any{
					"grants": []GrantRecord{
						{
							ID:           11,
							TargetDomain: "example.com",
							ApproverName: "Bob",
							Status:       "active",
							WindowStart:  now.Add(-time.Hour),
							WindowEnd:    now.Add(15 * time.Minute),
						},
					},
				}), nil
			}),
		},
	}

	grants, err := g.RefreshCache(context.Background())
	if err != nil || len(grants) != 1 {
		t.Fatalf("RefreshCache: grants=%d err=%v", len(grants), err)
	}

	// Make HTTP fail to prove checks are satisfied from refreshed cache.
	g.HTTPClient = &http.Client{
		Transport: roundTripFunc(func(r *http.Request) (*http.Response, error) {
			return nil, errors.New("offline")
		}),
	}

	res, err := g.Check(context.Background(), "api.example.com")
	if err != nil || !res.Authorized || !res.FromCache || res.GrantID != 11 {
		t.Fatalf("subdomain check from refreshed cache: res=%+v err=%v", res, err)
	}

	res, err = g.Check(context.Background(), "other.org")
	if err != nil || res.Authorized {
		t.Fatalf("uncovered domain from refreshed cache: res=%+v err=%v", res, err)
	}

	// After window_end passes (still within TTL), grant must be denied.
	now = now.Add(20 * time.Minute)
	res, err = g.Check(context.Background(), "api.example.com")
	if err != nil || res.Authorized {
		t.Fatalf("expired grant from refreshed cache should be denied: res=%+v err=%v", res, err)
	}
}

func TestProxyEnv(t *testing.T) {
	cfg := testConfig(t, 300)
	env := ProxyEnv([]string{"PATH=/usr/bin", "HTTP_PROXY=http://old:8080"}, cfg, "example.com", 42)
	got := map[string]string{}
	for _, kv := range env {
		k, v, ok := strings.Cut(kv, "=")
		if ok {
			got[k] = v
		}
	}
	wantProxy := "socks5h://127.0.0.1:1080"
	for _, k := range []string{"ALL_PROXY", "HTTP_PROXY", "HTTPS_PROXY", "all_proxy", "http_proxy", "https_proxy"} {
		if got[k] != wantProxy {
			t.Errorf("%s = %q, want %q", k, got[k], wantProxy)
		}
	}
	if got["PROXYGATE_DOMAIN"] != "example.com" || got["PROXYGATE_GRANT_ID"] != "42" {
		t.Errorf("unexpected proxygate metadata env: %+v", got)
	}
}
