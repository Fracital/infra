package proxygate

import "strings"

// NormalizeDomain trims whitespace, lowercases, and strips trailing dots.
// It returns "" when the input is empty or not a valid hostname shape.
func NormalizeDomain(raw string) string {
	d := strings.ToLower(strings.TrimSpace(raw))
	d = strings.TrimRight(d, ".")
	if d == "" || len(d) > 253 {
		return ""
	}
	if strings.HasPrefix(d, ".") || strings.Contains(d, "..") {
		return ""
	}
	labels := strings.Split(d, ".")
	for i, lbl := range labels {
		if i == 0 && lbl == "*" {
			if len(labels) < 3 {
				return ""
			}
			continue
		}
		if len(lbl) == 0 || len(lbl) > 63 {
			return ""
		}
		if lbl[0] == '-' || lbl[len(lbl)-1] == '-' {
			return ""
		}
		for j := 0; j < len(lbl); j++ {
			c := lbl[j]
			if !((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-') {
				return ""
			}
		}
	}
	return d
}

// DomainMatches reports whether a grant for grantDomain covers queryDomain.
// Matching is case insensitive and ignores trailing dots. A grant for a
// registrable domain such as example.com covers example.com and subdomains
// such as sub.example.com, while a grant for sub.example.com does not cover
// example.com. A leading wildcard grant (*.example.com) covers subdomains only.
func DomainMatches(grantDomain, queryDomain string) bool {
	grant := NormalizeDomain(grantDomain)
	query := NormalizeDomain(queryDomain)
	if grant == "" || query == "" || strings.HasPrefix(query, "*.") {
		return false
	}
	if strings.HasPrefix(grant, "*.") {
		base := grant[2:]
		if !strings.Contains(base, ".") {
			return false
		}
		return strings.HasSuffix(query, "."+base)
	}
	if query == grant {
		return true
	}
	if !strings.Contains(grant, ".") {
		return false
	}
	return strings.HasSuffix(query, "."+grant)
}
