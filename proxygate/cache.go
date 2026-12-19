package proxygate

import (
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"time"
)

// GrantRecord mirrors the estrohelp /api/account/authorizations grant object.
type GrantRecord struct {
	ID                int       `json:"id"`
	UserID            int       `json:"user_id"`
	TargetDomain      string    `json:"target_domain"`
	TargetScope       string    `json:"target_scope"`
	ApproverName      string    `json:"approver_name"`
	ApproverEmail     string    `json:"approver_email"`
	AuthorizationRef  string    `json:"authorization_ref"`
	TechniquesAllowed string    `json:"techniques_allowed"`
	RulesOfEngagement string    `json:"rules_of_engagement"`
	WindowStart       time.Time `json:"window_start"`
	WindowEnd         time.Time `json:"window_end"`
	Status            string    `json:"status"`
}

// CheckResult is returned by estrohelp /api/account/authorizations/check and by Gate.Check.
type CheckResult struct {
	Authorized        bool       `json:"authorized"`
	Domain            string     `json:"domain"`
	GrantID           int        `json:"grant_id,omitempty"`
	TargetDomain      string     `json:"target_domain,omitempty"`
	ApproverName      string     `json:"approver_name,omitempty"`
	ApproverEmail     string     `json:"approver_email,omitempty"`
	AuthorizationRef  string     `json:"authorization_ref,omitempty"`
	TechniquesAllowed string     `json:"techniques_allowed,omitempty"`
	WindowStart       *time.Time `json:"window_start,omitempty"`
	WindowEnd         *time.Time `json:"window_end,omitempty"`
	FromCache         bool       `json:"from_cache,omitempty"`
}

type CachedCheck struct {
	FetchedAt time.Time   `json:"fetched_at"`
	Result    CheckResult `json:"result"`
}

// CacheFile stores both bulk-refreshed grants and per-domain check results.
type CacheFile struct {
	RefreshedAt time.Time              `json:"refreshed_at,omitempty"`
	Grants      []GrantRecord          `json:"grants,omitempty"`
	Checks      map[string]CachedCheck `json:"checks,omitempty"`
}

func loadCache(path string) (*CacheFile, error) {
	if path == "" {
		return &CacheFile{Checks: map[string]CachedCheck{}}, nil
	}
	raw, err := os.ReadFile(path)
	if err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return &CacheFile{Checks: map[string]CachedCheck{}}, nil
		}
		return nil, err
	}
	var cf CacheFile
	if err := json.Unmarshal(raw, &cf); err != nil {
		return nil, err
	}
	if cf.Checks == nil {
		cf.Checks = map[string]CachedCheck{}
	}
	return &cf, nil
}

func saveCache(path string, cf *CacheFile) error {
	if path == "" {
		return nil
	}
	dir := filepath.Dir(path)
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return err
	}
	data, err := json.MarshalIndent(cf, "", "\t")
	if err != nil {
		return err
	}
	data = append(data, '\n')
	tmp, err := os.CreateTemp(dir, ".proxygate-cache-*.tmp")
	if err != nil {
		return err
	}
	tmpPath := tmp.Name()
	if err := tmp.Chmod(0o600); err != nil {
		tmp.Close()
		os.Remove(tmpPath)
		return err
	}
	if _, err := tmp.Write(data); err != nil {
		tmp.Close()
		os.Remove(tmpPath)
		return err
	}
	if err := tmp.Close(); err != nil {
		os.Remove(tmpPath)
		return err
	}
	return os.Rename(tmpPath, path)
}

// SelectActiveGrant picks the best active grant covering domain at time now.
func SelectActiveGrant(grants []GrantRecord, domain string, now time.Time) *GrantRecord {
	query := NormalizeDomain(domain)
	if query == "" {
		return nil
	}
	var best *GrantRecord
	bestExact := false
	for i := range grants {
		g := &grants[i]
		if g.Status != "active" {
			continue
		}
		if now.Before(g.WindowStart) || !now.Before(g.WindowEnd) {
			continue
		}
		if !DomainMatches(g.TargetDomain, query) {
			continue
		}
		exact := NormalizeDomain(g.TargetDomain) == query
		if best == nil || (exact && !bestExact) || (exact == bestExact && g.WindowEnd.After(best.WindowEnd)) {
			best = g
			bestExact = exact
		}
	}
	return best
}
