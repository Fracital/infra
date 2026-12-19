package proxygate

import (
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"os"
	"path/filepath"
	"strconv"
	"strings"
)

const (
	DefaultTokenEnv        = "ESTROHELP_API_KEY"
	DefaultCacheTTLSeconds = 300
	DefaultConfigRelPath   = ".config/proxygate/config.json"
	DefaultCacheRelPath    = ".cache/proxygate/grants.json"
)

// Config holds the runtime settings for proxygate.
type Config struct {
	APIBaseURL       string   `json:"api_base_url"`
	TokenEnv         string   `json:"token_env"`
	SOCKS5Host       string   `json:"socks5_host"`
	SOCKS5Port       int      `json:"socks5_port"`
	AllowedCountries []string `json:"allowed_countries"`
	CacheTTLSeconds  int      `json:"cache_ttl_seconds"`
	CacheFile        string   `json:"cache_file,omitempty"`
}

// DefaultConfigPath returns PROXYGATE_CONFIG if set, otherwise ~/.config/proxygate/config.json.
func DefaultConfigPath() (string, error) {
	if p := strings.TrimSpace(os.Getenv("PROXYGATE_CONFIG")); p != "" {
		return expandHome(p)
	}
	if xdg := strings.TrimSpace(os.Getenv("XDG_CONFIG_HOME")); xdg != "" {
		return filepath.Join(xdg, "proxygate", "config.json"), nil
	}
	home, err := os.UserHomeDir()
	if err != nil {
		return "", fmt.Errorf("resolve home dir: %w", err)
	}
	return filepath.Join(home, DefaultConfigRelPath), nil
}

// LoadConfig reads and validates a JSON config file.
func LoadConfig(path string) (*Config, error) {
	resolved, err := expandHome(path)
	if err != nil {
		return nil, err
	}
	raw, err := os.ReadFile(resolved)
	if err != nil {
		return nil, fmt.Errorf("read config %s: %w", resolved, err)
	}
	var cfg Config
	if err := json.Unmarshal(raw, &cfg); err != nil {
		return nil, fmt.Errorf("parse config %s: %w", resolved, err)
	}
	if err := cfg.NormalizeAndValidate(); err != nil {
		return nil, err
	}
	return &cfg, nil
}

// NormalizeAndValidate fills defaults and checks required fields.
func (c *Config) NormalizeAndValidate() error {
	c.APIBaseURL = strings.TrimRight(strings.TrimSpace(c.APIBaseURL), "/")
	if c.APIBaseURL == "" {
		return errors.New("api_base_url is required")
	}
	if !strings.HasPrefix(c.APIBaseURL, "http://") && !strings.HasPrefix(c.APIBaseURL, "https://") {
		return errors.New("api_base_url must start with http:// or https://")
	}
	c.TokenEnv = strings.TrimSpace(c.TokenEnv)
	if c.TokenEnv == "" {
		c.TokenEnv = DefaultTokenEnv
	}
	c.SOCKS5Host = strings.TrimSpace(c.SOCKS5Host)
	if c.SOCKS5Host == "" {
		return errors.New("socks5_host is required")
	}
	if c.SOCKS5Port <= 0 || c.SOCKS5Port > 65535 {
		return errors.New("socks5_port must be between 1 and 65535")
	}
	if c.CacheTTLSeconds < 0 {
		return errors.New("cache_ttl_seconds must be >= 0")
	}
	if c.CacheTTLSeconds == 0 {
		c.CacheTTLSeconds = DefaultCacheTTLSeconds
	}
	countries := make([]string, 0, len(c.AllowedCountries))
	seen := map[string]bool{}
	for _, cc := range c.AllowedCountries {
		norm := strings.ToLower(strings.TrimSpace(cc))
		if norm == "" || seen[norm] {
			continue
		}
		seen[norm] = true
		countries = append(countries, norm)
	}
	c.AllowedCountries = countries

	c.CacheFile = strings.TrimSpace(c.CacheFile)
	if c.CacheFile != "" {
		expanded, err := expandHome(c.CacheFile)
		if err != nil {
			return err
		}
		c.CacheFile = expanded
	}
	return nil
}

// ResolvedCachePath returns the configured cache file path, or the default path under XDG_CACHE_HOME / ~/.cache.
func (c *Config) ResolvedCachePath() (string, error) {
	if c.CacheFile != "" {
		return c.CacheFile, nil
	}
	if xdg := strings.TrimSpace(os.Getenv("XDG_CACHE_HOME")); xdg != "" {
		return filepath.Join(xdg, "proxygate", "grants.json"), nil
	}
	home, err := os.UserHomeDir()
	if err != nil {
		return "", fmt.Errorf("resolve home dir: %w", err)
	}
	return filepath.Join(home, DefaultCacheRelPath), nil
}

// ProxyURL returns the socks5h:// URL so DNS resolution stays inside the proxy.
func (c *Config) ProxyURL() string {
	return "socks5h://" + net.JoinHostPort(c.SOCKS5Host, strconv.Itoa(c.SOCKS5Port))
}

func expandHome(path string) (string, error) {
	if path == "~" || strings.HasPrefix(path, "~/") {
		home, err := os.UserHomeDir()
		if err != nil {
			return "", fmt.Errorf("resolve home dir: %w", err)
		}
		if path == "~" {
			return home, nil
		}
		return filepath.Join(home, path[2:]), nil
	}
	return path, nil
}
