package proxygate

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"os"
	"strings"
	"time"
)

const (
	ExitAuthorized = 0
	ExitDenied     = 3
	ExitError      = 4
)

// Gate queries the estrohelp grant API and manages the local grant cache.
type Gate struct {
	Config     *Config
	HTTPClient *http.Client
	Now        func() time.Time
	Getenv     func(string) string
	CachePath  string
}

// NewGate constructs a Gate with default HTTP client, clock, and cache path.
func NewGate(cfg *Config) (*Gate, error) {
	cachePath, err := cfg.ResolvedCachePath()
	if err != nil {
		return nil, err
	}
	return &Gate{
		Config:     cfg,
		HTTPClient: &http.Client{Timeout: 10 * time.Second},
		Now:        func() time.Time { return time.Now().UTC() },
		Getenv:     os.Getenv,
		CachePath:  cachePath,
	}, nil
}

func (g *Gate) now() time.Time {
	if g.Now != nil {
		return g.Now().UTC()
	}
	return time.Now().UTC()
}

func (g *Gate) token() (string, error) {
	getenv := g.Getenv
	if getenv == nil {
		getenv = os.Getenv
	}
	tok := strings.TrimSpace(getenv(g.Config.TokenEnv))
	if tok == "" {
		return "", fmt.Errorf("missing API token in environment variable %s", g.Config.TokenEnv)
	}
	return tok, nil
}

func (g *Gate) httpClient() *http.Client {
	if g.HTTPClient != nil {
		return g.HTTPClient
	}
	return &http.Client{Timeout: 10 * time.Second}
}

// Check verifies whether domain is authorized.
// It checks the local cache first (honoring both TTL and grant window_end),
// then queries the estrohelp grant API and updates the cache.
// On network or API errors without a valid unexpired cached grant, it fails
// closed by returning an error (which maps to ExitError).
func (g *Gate) Check(ctx context.Context, rawDomain string) (*CheckResult, error) {
	domain := NormalizeDomain(rawDomain)
	if domain == "" || strings.HasPrefix(domain, "*.") {
		return nil, fmt.Errorf("invalid domain %q", rawDomain)
	}

	now := g.now()
	ttl := time.Duration(g.Config.CacheTTLSeconds) * time.Second

	cache, cacheErr := loadCache(g.CachePath)
	if cacheErr == nil {
		if res, hit := lookupCache(cache, domain, now, ttl); hit {
			return res, nil
		}
	}

	res, err := g.fetchCheck(ctx, domain)
	if err != nil {
		return nil, err
	}

	// Defense in depth: even a fresh API response with an expired window is denied.
	if res.Authorized && (res.WindowEnd == nil || !now.Before(*res.WindowEnd)) {
		res.Authorized = false
	}

	if cacheErr == nil {
		cache.Checks[domain] = CachedCheck{
			FetchedAt: now,
			Result:    *res,
		}
		_ = saveCache(g.CachePath, cache)
	}
	return res, nil
}

// RefreshCache downloads the caller's grants from estrohelp and saves them to the cache file.
func (g *Gate) RefreshCache(ctx context.Context) ([]GrantRecord, error) {
	tok, err := g.token()
	if err != nil {
		return nil, err
	}
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, g.Config.APIBaseURL+"/api/account/authorizations", nil)
	if err != nil {
		return nil, err
	}
	req.Header.Set("Authorization", "Bearer "+tok)
	req.Header.Set("Accept", "application/json")

	resp, err := g.httpClient().Do(req)
	if err != nil {
		return nil, fmt.Errorf("request authorizations: %w", err)
	}
	defer resp.Body.Close()

	body, err := io.ReadAll(io.LimitReader(resp.Body, 4<<20))
	if err != nil {
		return nil, fmt.Errorf("read response: %w", err)
	}
	if resp.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("estrohelp API returned status %d: %s", resp.StatusCode, strings.TrimSpace(string(body)))
	}
	var payload struct {
		Grants []GrantRecord `json:"grants"`
	}
	if err := json.Unmarshal(body, &payload); err != nil {
		return nil, fmt.Errorf("decode authorizations: %w", err)
	}

	cache, err := loadCache(g.CachePath)
	if err != nil {
		cache = &CacheFile{Checks: map[string]CachedCheck{}}
	}
	cache.RefreshedAt = g.now()
	cache.Grants = payload.Grants
	cache.Checks = map[string]CachedCheck{}
	if err := saveCache(g.CachePath, cache); err != nil {
		return nil, fmt.Errorf("write cache %s: %w", g.CachePath, err)
	}
	return payload.Grants, nil
}

func (g *Gate) fetchCheck(ctx context.Context, domain string) (*CheckResult, error) {
	tok, err := g.token()
	if err != nil {
		return nil, err
	}
	endpoint := g.Config.APIBaseURL + "/api/account/authorizations/check?domain=" + url.QueryEscape(domain)
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, endpoint, nil)
	if err != nil {
		return nil, err
	}
	req.Header.Set("Authorization", "Bearer "+tok)
	req.Header.Set("Accept", "application/json")

	resp, err := g.httpClient().Do(req)
	if err != nil {
		return nil, fmt.Errorf("check authorization: %w", err)
	}
	defer resp.Body.Close()

	body, err := io.ReadAll(io.LimitReader(resp.Body, 1<<20))
	if err != nil {
		return nil, fmt.Errorf("read check response: %w", err)
	}
	if resp.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("estrohelp check returned status %d: %s", resp.StatusCode, strings.TrimSpace(string(body)))
	}
	var res CheckResult
	if err := json.Unmarshal(body, &res); err != nil {
		return nil, fmt.Errorf("decode check response: %w", err)
	}
	if res.Domain == "" {
		res.Domain = domain
	}
	return &res, nil
}

func lookupCache(cf *CacheFile, domain string, now time.Time, ttl time.Duration) (*CheckResult, bool) {
	if cf == nil || ttl <= 0 {
		return nil, false
	}
	if entry, ok := cf.Checks[domain]; ok {
		if now.Before(entry.FetchedAt.Add(ttl)) {
			res := entry.Result
			res.FromCache = true
			if res.Authorized && (res.WindowEnd == nil || !now.Before(*res.WindowEnd)) {
				res.Authorized = false
			}
			return &res, true
		}
	}
	if !cf.RefreshedAt.IsZero() && now.Before(cf.RefreshedAt.Add(ttl)) {
		match := SelectActiveGrant(cf.Grants, domain, now)
		if match != nil {
			ws := match.WindowStart
			we := match.WindowEnd
			return &CheckResult{
				Authorized:        true,
				Domain:            domain,
				GrantID:           match.ID,
				TargetDomain:      match.TargetDomain,
				ApproverName:      match.ApproverName,
				ApproverEmail:     match.ApproverEmail,
				AuthorizationRef:  match.AuthorizationRef,
				TechniquesAllowed: match.TechniquesAllowed,
				WindowStart:       &ws,
				WindowEnd:         &we,
				FromCache:         true,
			}, true
		}
		return &CheckResult{
			Authorized: false,
			Domain:     domain,
			FromCache:  true,
		}, true
	}
	return nil, false
}

// ProxyEnv returns a copy of baseEnv with ALL_PROXY, HTTP_PROXY, HTTPS_PROXY
// (and lowercase variants) set to the configured SOCKS5 proxy URL.
func ProxyEnv(baseEnv []string, cfg *Config, domain string, grantID int) []string {
	proxyURL := cfg.ProxyURL()
	overrides := map[string]string{
		"ALL_PROXY":        proxyURL,
		"all_proxy":        proxyURL,
		"HTTP_PROXY":       proxyURL,
		"http_proxy":       proxyURL,
		"HTTPS_PROXY":      proxyURL,
		"https_proxy":      proxyURL,
		"PROXYGATE_DOMAIN": domain,
	}
	if grantID > 0 {
		overrides["PROXYGATE_GRANT_ID"] = fmt.Sprintf("%d", grantID)
	}
	out := make([]string, 0, len(baseEnv)+len(overrides))
	for _, kv := range baseEnv {
		k, _, ok := strings.Cut(kv, "=")
		if ok {
			if _, replaced := overrides[k]; replaced {
				continue
			}
		}
		out = append(out, kv)
	}
	for k, v := range overrides {
		out = append(out, k+"="+v)
	}
	return out
}

// ErrUnauthorized is returned when a domain has no active grant.
var ErrUnauthorized = errors.New("domain not authorized")
