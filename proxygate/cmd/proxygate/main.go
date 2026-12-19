package main

import (
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"os"
	"os/exec"
	"strings"

	"github.com/Fracital/infra/proxygate"
)

func main() {
	os.Exit(run(os.Args[1:]))
}

func run(args []string) int {
	if len(args) == 0 {
		usage()
		return proxygate.ExitError
	}

	// Allow --config before the subcommand as well as after it.
	var globalConfig string
	for len(args) > 0 && strings.HasPrefix(args[0], "-") {
		if args[0] == "-h" || args[0] == "--help" {
			usage()
			return 0
		}
		if args[0] == "--config" || args[0] == "-c" {
			if len(args) < 2 {
				fmt.Fprintln(os.Stderr, "proxygate: --config requires a path")
				return proxygate.ExitError
			}
			globalConfig = args[1]
			args = args[2:]
			continue
		}
		if strings.HasPrefix(args[0], "--config=") {
			globalConfig = strings.TrimPrefix(args[0], "--config=")
			args = args[1:]
			continue
		}
		fmt.Fprintf(os.Stderr, "proxygate: unknown flag %s\n", args[0])
		return proxygate.ExitError
	}

	if len(args) == 0 {
		usage()
		return proxygate.ExitError
	}

	cmd := args[0]
	rest := args[1:]

	switch cmd {
	case "check":
		return cmdCheck(globalConfig, rest)
	case "run":
		return cmdRun(globalConfig, rest)
	case "countries":
		return cmdCountries(globalConfig, rest)
	case "cache":
		return cmdCache(globalConfig, rest)
	case "help", "-h", "--help":
		usage()
		return 0
	default:
		fmt.Fprintf(os.Stderr, "proxygate: unknown command %q\n", cmd)
		usage()
		return proxygate.ExitError
	}
}

func loadGate(configFlag string) (*proxygate.Gate, error) {
	path := strings.TrimSpace(configFlag)
	if path == "" {
		var err error
		path, err = proxygate.DefaultConfigPath()
		if err != nil {
			return nil, err
		}
	}
	cfg, err := proxygate.LoadConfig(path)
	if err != nil {
		return nil, err
	}
	return proxygate.NewGate(cfg)
}

func cmdCheck(globalConfig string, args []string) int {
	fs := flag.NewFlagSet("check", flag.ContinueOnError)
	fs.SetOutput(os.Stderr)
	cfgPath := fs.String("config", globalConfig, "path to proxygate config JSON")
	domain := fs.String("domain", "", "target domain to check")
	asJSON := fs.Bool("json", false, "output result as JSON")
	if err := fs.Parse(args); err != nil {
		return proxygate.ExitError
	}
	if strings.TrimSpace(*domain) == "" {
		fmt.Fprintln(os.Stderr, "proxygate check: --domain is required")
		return proxygate.ExitError
	}

	gate, err := loadGate(*cfgPath)
	if err != nil {
		fmt.Fprintf(os.Stderr, "proxygate check: %v\n", err)
		return proxygate.ExitError
	}

	res, err := gate.Check(context.Background(), *domain)
	if err != nil {
		fmt.Fprintf(os.Stderr, "proxygate check: %v\n", err)
		return proxygate.ExitError
	}

	if *asJSON {
		enc := json.NewEncoder(os.Stdout)
		enc.SetIndent("", "\t")
		_ = enc.Encode(res)
	} else if res.Authorized {
		fmt.Fprintf(os.Stdout, "authorized domain=%s target=%s approver=%s (%s) until=%s\n",
			res.Domain, res.TargetDomain, res.ApproverName, res.ApproverEmail, res.WindowEnd.Format("2006-01-02T15:04:05Z"))
	} else {
		fmt.Fprintf(os.Stderr, "denied domain=%s\n", res.Domain)
	}

	if res.Authorized {
		return proxygate.ExitAuthorized
	}
	return proxygate.ExitDenied
}

func cmdRun(globalConfig string, args []string) int {
	// Split on "--" so child command flags are not parsed by proxygate.
	flagArgs := args
	var cmdArgs []string
	for i, a := range args {
		if a == "--" {
			flagArgs = args[:i]
			cmdArgs = args[i+1:]
			break
		}
	}

	fs := flag.NewFlagSet("run", flag.ContinueOnError)
	fs.SetOutput(os.Stderr)
	cfgPath := fs.String("config", globalConfig, "path to proxygate config JSON")
	domain := fs.String("domain", os.Getenv("PROXYGATE_DOMAIN"), "target domain to authorize before running")
	if err := fs.Parse(flagArgs); err != nil {
		return proxygate.ExitError
	}
	if len(cmdArgs) == 0 {
		cmdArgs = fs.Args()
	}
	if len(cmdArgs) == 0 {
		fmt.Fprintln(os.Stderr, "proxygate run: command is required after --")
		return proxygate.ExitError
	}
	if strings.TrimSpace(*domain) == "" {
		fmt.Fprintln(os.Stderr, "proxygate run: --domain (or PROXYGATE_DOMAIN) is required")
		return proxygate.ExitError
	}

	gate, err := loadGate(*cfgPath)
	if err != nil {
		fmt.Fprintf(os.Stderr, "proxygate run: %v\n", err)
		return proxygate.ExitError
	}

	res, err := gate.Check(context.Background(), *domain)
	if err != nil {
		fmt.Fprintf(os.Stderr, "proxygate run: authorization check failed (failing closed): %v\n", err)
		return proxygate.ExitError
	}
	if !res.Authorized {
		fmt.Fprintf(os.Stderr, "proxygate run: refused, domain %s is not authorized\n", res.Domain)
		return proxygate.ExitDenied
	}

	child := exec.Command(cmdArgs[0], cmdArgs[1:]...)
	child.Stdin = os.Stdin
	child.Stdout = os.Stdout
	child.Stderr = os.Stderr
	child.Env = proxygate.ProxyEnv(os.Environ(), gate.Config, res.Domain, res.GrantID)

	if err := child.Run(); err != nil {
		var exitErr *exec.ExitError
		if errors.As(err, &exitErr) {
			return exitErr.ExitCode()
		}
		fmt.Fprintf(os.Stderr, "proxygate run: exec failed: %v\n", err)
		return proxygate.ExitError
	}
	return 0
}

func cmdCountries(globalConfig string, args []string) int {
	fs := flag.NewFlagSet("countries", flag.ContinueOnError)
	fs.SetOutput(os.Stderr)
	cfgPath := fs.String("config", globalConfig, "path to proxygate config JSON")
	asJSON := fs.Bool("json", false, "output countries as JSON")
	if err := fs.Parse(args); err != nil {
		return proxygate.ExitError
	}
	gate, err := loadGate(*cfgPath)
	if err != nil {
		fmt.Fprintf(os.Stderr, "proxygate countries: %v\n", err)
		return proxygate.ExitError
	}
	if *asJSON {
		enc := json.NewEncoder(os.Stdout)
		enc.SetIndent("", "\t")
		_ = enc.Encode(gate.Config.AllowedCountries)
		return 0
	}
	for _, cc := range gate.Config.AllowedCountries {
		fmt.Fprintln(os.Stdout, cc)
	}
	return 0
}

func cmdCache(globalConfig string, args []string) int {
	fs := flag.NewFlagSet("cache", flag.ContinueOnError)
	fs.SetOutput(os.Stderr)
	cfgPath := fs.String("config", globalConfig, "path to proxygate config JSON")
	if err := fs.Parse(args); err != nil {
		return proxygate.ExitError
	}
	gate, err := loadGate(*cfgPath)
	if err != nil {
		fmt.Fprintf(os.Stderr, "proxygate cache: %v\n", err)
		return proxygate.ExitError
	}
	grants, err := gate.RefreshCache(context.Background())
	if err != nil {
		fmt.Fprintf(os.Stderr, "proxygate cache: %v\n", err)
		return proxygate.ExitError
	}
	fmt.Fprintf(os.Stdout, "cached %d grants to %s\n", len(grants), gate.CachePath)
	return 0
}

func usage() {
	fmt.Fprintln(os.Stderr, `usage:
  proxygate check --domain <domain> [--config <path>] [--json]
  proxygate run --domain <domain> [--config <path>] -- <command> [args...]
  proxygate countries [--config <path>] [--json]
  proxygate cache [--config <path>]`)
}
