#!/usr/bin/env python3
"""Unit tests for the server-side holywisp-rbac-exec policy engine and config sanitizer."""

import importlib.machinery
import importlib.util
import os
import tempfile
import unittest
from pathlib import Path

SCRIPT_PATH = Path(__file__).resolve().parent.parent / "ansible" / "roles" / "edge_wisp" / "files" / "holywisp-rbac-exec"
loader = importlib.machinery.SourceFileLoader("holywisp_rbac_exec", str(SCRIPT_PATH))
spec = importlib.util.spec_from_loader("holywisp_rbac_exec", loader)
rbac = importlib.util.module_from_spec(spec)
loader.exec_module(rbac)


class TestHolywispRbac(unittest.TestCase):
    def setUp(self):
        self.td = tempfile.TemporaryDirectory()
        root = Path(self.td.name)
        self.conf_dir = root / "etc_holywisp"
        (self.conf_dir / "sites-available").mkdir(parents=True)
        (self.conf_dir / "sites-enabled").mkdir(parents=True)
        self.policy_path = self.conf_dir / "rbac.json"
        self.auth_dir = root / "authorized_keys.d"
        self.auth_dir.mkdir(parents=True)

        # Core site used to test domain conflict & protection checks.
        (self.conf_dir / "sites-available" / "fracital.conf").write_text(
            "server {\n    listen 443;\n    server_name fracit.al *.fracit.al;\n}\n",
            encoding="utf-8",
        )
        (self.conf_dir / "sites-available" / "splash.conf").write_text(
            "server {\n    listen 443;\n    server_name splash.best splash.internal;\n    location / {\n        proxy_pass http://172.16.5.223:4780;\n    }\n}\n",
            encoding="utf-8",
        )
        (self.conf_dir / "sites-available" / "achroma.conf").write_text(
            "server {\n    listen 443;\n    server_name achromaon.top byod.achromaon.top;\n    location / {\n        proxy_pass http://172.16.5.224:8080;\n    }\n}\n",
            encoding="utf-8",
        )

        self.policy = {
            "version": 1,
            "core_protected_domains": sorted(rbac.CORE_PROTECTED_DOMAINS),
            "core_protected_sites": sorted(rbac.CORE_PROTECTED_SITES),
            "principals": {
                "rhw": {
                    "role": "tenant_admin",
                    "unix_user": "deploy-rhw",
                    "enabled": True,
                    "sites": ["splash"],
                    "site_prefixes": ["splash-", "rhw-"],
                    "max_sites": 10,
                    "allowed_upstreams": ["172.16.5.223"],
                    "allowed_static_roots": ["/srv/edge-sites/splash", "/srv/edge-sites/rhw"],
                    "allowed_domains": ["splash.best", "*.splash.best", "splash.internal"],
                    "allow_custom_domains": True,
                    "permissions": list(rbac.ROLE_DEFAULT_PERMS["tenant_admin"]),
                    "keys": [
                        {
                            "id": "k1",
                            "pubkey": "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIKwCd7Yv7qlE0+8dTq9O1dA/vdKCVTr5apyL9LKKWF85 rhw",
                        }
                    ],
                    "created_by": "seed",
                },
                "carbon": {
                    "role": "tenant",
                    "unix_user": "deploy-carbon",
                    "enabled": True,
                    "sites": ["achroma"],
                    "site_prefixes": ["achroma-"],
                    "max_sites": 5,
                    "allowed_upstreams": ["172.16.5.224"],
                    "allowed_static_roots": ["/srv/edge-sites/achroma"],
                    "allowed_domains": ["achromaon.top", "*.achromaon.top", "achroma.internal"],
                    "allow_custom_domains": False,
                    "permissions": list(rbac.ROLE_DEFAULT_PERMS["tenant"]),
                    "keys": [
                        {
                            "id": "k1",
                            "pubkey": "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIDhvLq2hseG5Dnlwmg9zri4xDpkZySgP3N/VBDfycEA/ carbon@achroma",
                        }
                    ],
                    "created_by": "seed",
                },
            },
        }
        rbac.save_policy(self.policy, policy_path=self.policy_path)

    def tearDown(self):
        self.td.cleanup()

    def _call(self, caller_name, action, params=None):
        if caller_name == "root":
            cfg = {"role": "admin", "unix_user": "root", "enabled": True, "permissions": rbac.ROLE_DEFAULT_PERMS["admin"]}
        else:
            cfg = self.policy["principals"][caller_name]
        resp, _ = rbac.handle_rpc(
            {"action": action, "params": params or {}},
            caller_name,
            cfg,
            self.policy,
            policy_path=self.policy_path,
            conf_dir=self.conf_dir,
            auth_dir=self.auth_dir,
            dry_env=True,
        )
        return resp

    def test_carbon_scoped_site_access(self):
        listed = self._call("carbon", "site.list")
        self.assertTrue(listed["ok"])
        self.assertEqual([s["site"] for s in listed["sites"]], ["achroma"])

        read_ok = self._call("carbon", "site.read", {"site": "achroma"})
        self.assertTrue(read_ok["ok"])
        self.assertIn("172.16.5.224:8080", read_ok["content"])

        with self.assertRaises(PermissionError):
            self._call("carbon", "site.read", {"site": "splash"})
        with self.assertRaises(PermissionError):
            self._call("carbon", "site.read", {"site": "fracital"})

    def test_carbon_cannot_delegate_or_hijack_domains_or_upstreams(self):
        with self.assertRaises(PermissionError):
            self._call(
                "carbon",
                "user.grant",
                {
                    "principal": "carbon-sub",
                    "role": "tenant",
                    "sites": ["achroma"],
                },
            )

        with self.assertRaises(ValueError):
            self._call(
                "carbon",
                "site.upsert",
                {
                    "site": "achroma",
                    "serverNames": ["fracit.al"],
                    "proxyPass": "http://172.16.5.224:8080",
                },
            )

        with self.assertRaises(ValueError):
            self._call(
                "carbon",
                "site.upsert",
                {
                    "site": "achroma",
                    "serverNames": ["achromaon.top"],
                    "proxyPass": "http://172.16.5.3:9080",
                },
            )

        with self.assertRaises(ValueError):
            self._call(
                "carbon",
                "site.upsert",
                {
                    "site": "achroma",
                    "content": "server {\n listen 443;\n server_name achromaon.top;\n use fracital_bot;\n}\n",
                },
            )

        with self.assertRaises(ValueError):
            self._call(
                "carbon",
                "site.upsert",
                {
                    "site": "achroma",
                    "content": "server {\n listen 443;\n server_name achromaon.top;\n wisp /wisp/ {\n egress all;\n }\n}\n",
                },
            )

        with self.assertRaises(ValueError):
            self._call(
                "carbon",
                "site.upsert",
                {
                    "site": "achroma",
                    "content": "server {\n listen 443;\n server_name achromaon.top;\n location / { proxy_set_header X-K ${KN_EDGE_TOKEN}; proxy_pass http://172.16.5.224:8080; }\n}\n",
                },
            )

    def test_rhw_tenant_admin_creates_service_and_delegates_subuser(self):
        created = self._call(
            "rhw",
            "site.upsert",
            {
                "site": "rhw-api",
                "serverNames": ["api.splashcustom.org"],
                "proxyPass": "http://172.16.5.223:8080",
            },
        )
        self.assertTrue(created["ok"])
        self.assertTrue((self.conf_dir / "sites-available" / "rhw-api.conf").exists())

        # Domain collision against carbon's domain must still fail even with allow_custom_domains=True.
        with self.assertRaises(ValueError):
            self._call(
                "rhw",
                "site.upsert",
                {
                    "site": "rhw-evil",
                    "serverNames": ["achromaon.top"],
                    "proxyPass": "http://172.16.5.223:8080",
                },
            )

        # Grant a delegated sub-user strictly within rhw scope (with a distinct key).
        granted = self._call(
            "rhw",
            "user.grant",
            {
                "principal": "rhw-dev",
                "role": "tenant",
                "sites": ["rhw-api"],
                "allowedUpstreams": ["172.16.5.223"],
                "allowedDomains": ["api.splashcustom.org"],
                "pubkey": "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIJMockRhwDevKeyNotUsedElsewhereForTesting12 rhw-dev",
            },
        )
        self.assertTrue(granted["ok"])
        self.assertEqual(granted["principal"]["unixUser"], "deploy-rhw-dev")
        unified = (self.auth_dir / "holywisp").read_text(encoding="utf-8")
        self.assertIn("--principal rhw-dev", unified)

        # Duplicate key owned by carbon must be rejected.
        with self.assertRaises(ValueError):
            self._call(
                "rhw",
                "user.grant",
                {
                    "principal": "rhw-dup",
                    "role": "tenant",
                    "sites": ["rhw-api"],
                    "allowedUpstreams": ["172.16.5.223"],
                    "allowedDomains": ["api.splashcustom.org"],
                    "pubkey": "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIDhvLq2hseG5Dnlwmg9zri4xDpkZySgP3N/VBDfycEA/ carbon@achroma",
                },
            )

        # Cannot escalate role or omit prefix.
        with self.assertRaises(PermissionError):
            self._call(
                "rhw",
                "user.grant",
                {
                    "principal": "rhw-admin",
                    "role": "admin",
                    "sites": ["splash"],
                },
            )
        with self.assertRaises(PermissionError):
            self._call(
                "rhw",
                "user.grant",
                {
                    "principal": "outside",
                    "role": "tenant",
                    "sites": ["splash"],
                },
            )

        revoked = self._call("rhw", "user.revoke", {"principal": "rhw-dev"})
        self.assertTrue(revoked["ok"])
        unified_after = (self.auth_dir / "holywisp").read_text(encoding="utf-8")
        self.assertNotIn("--principal rhw-dev", unified_after)

        deleted = self._call("rhw", "site.delete", {"site": "rhw-api"})
        self.assertTrue(deleted["ok"])
        self.assertFalse((self.conf_dir / "sites-available" / "rhw-api.conf").exists())

    def test_unified_holywisp_user_auth_resolution(self):
        prev_test = os.environ.get("HOLYWISP_RBAC_ALLOW_NONROOT_TEST")
        prev_sudo = os.environ.get("SUDO_USER")
        prev_auth = os.environ.get("SSH_USER_AUTH")
        auth_file = Path(self.td.name) / "ssh_user_auth"
        auth_file.write_text(
            "publickey ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIDhvLq2hseG5Dnlwmg9zri4xDpkZySgP3N/VBDfycEA/\n",
            encoding="utf-8",
        )
        os.environ["HOLYWISP_RBAC_ALLOW_NONROOT_TEST"] = "1"
        os.environ["SUDO_USER"] = "holywisp"
        try:
            # Missing SSH_USER_AUTH fails closed.
            os.environ.pop("SSH_USER_AUTH", None)
            with self.assertRaises(PermissionError):
                rbac.resolve_caller_context(None, self.policy)

            os.environ["SSH_USER_AUTH"] = str(auth_file)
            pname, pcfg = rbac.resolve_caller_context(None, self.policy)
            self.assertEqual(pname, "carbon")
            self.assertEqual(pcfg["role"], "tenant")

            # Spoofing requested_principal against authenticated key is refused.
            with self.assertRaises(PermissionError):
                rbac.resolve_caller_context("rhw", self.policy)
        finally:
            if prev_test is None:
                os.environ.pop("HOLYWISP_RBAC_ALLOW_NONROOT_TEST", None)
            else:
                os.environ["HOLYWISP_RBAC_ALLOW_NONROOT_TEST"] = prev_test
            if prev_sudo is None:
                os.environ.pop("SUDO_USER", None)
            else:
                os.environ["SUDO_USER"] = prev_sudo
            if prev_auth is None:
                os.environ.pop("SSH_USER_AUTH", None)
            else:
                os.environ["SSH_USER_AUTH"] = prev_auth

    def test_domain_ownership_workflow_and_isolation(self):
        # Promote rhw to test full domain ownership + transfer + cross-tenant isolation
        added = self._call(
            "rhw",
            "domain.add",
            {"domain": "mynew.rhwapp.org", "site": "splash"},
        )
        self.assertTrue(added["ok"])
        self.assertEqual(added["owner"], "rhw")

        # Register a BYOD domain owned by rhw
        byod_added = self._call(
            "rhw",
            "domain.add",
            {"domain": "custom-byod.rhwapp.org", "site": "splash", "byod": True},
        )
        self.assertTrue(byod_added["ok"])
        self.assertEqual(byod_added["mode"], "byod")

        # List shows owned domains
        dlist = self._call("rhw", "domain.list")
        self.assertTrue(dlist["ok"])
        names = {r["domain"] for r in dlist["domains"]}
        self.assertIn("mynew.rhwapp.org", names)
        self.assertIn("custom-byod.rhwapp.org", names)

        # Carbon CANNOT claim or remove rhw's domain or core protected domains
        with self.assertRaises(PermissionError):
            self._call("carbon", "domain.add", {"domain": "mynew.rhwapp.org", "site": "achroma"})
        with self.assertRaises(PermissionError):
            self._call("carbon", "domain.remove", {"domain": "mynew.rhwapp.org", "site": "splash"})
        with self.assertRaises(PermissionError):
            self._call("carbon", "domain.add", {"domain": "fracit.al", "site": "achroma"})

        # Carbon switches backend port within 172.16.5.224 (allowed) and fails outside (denied)
        sw_ok = self._call(
            "carbon",
            "domain.switch",
            {"domain": "achromaon.top", "site": "achroma", "proxyPass": "http://172.16.5.224:9090"},
        )
        self.assertTrue(sw_ok["ok"])
        with self.assertRaises(ValueError):
            self._call(
                "carbon",
                "domain.switch",
                {"domain": "achromaon.top", "site": "achroma", "proxyPass": "http://172.16.5.3:9080"},
            )

        # Domain verify returns ownership metadata
        ver = self._call("rhw", "domain.verify", {"domain": "mynew.rhwapp.org"})
        self.assertTrue(ver["ok"])
        self.assertEqual(ver["owner"], "rhw")

        # Transfer domain to delegated sub-user and remove
        self._call(
            "rhw",
            "user.grant",
            {
                "principal": "rhw-domuser",
                "role": "tenant",
                "sites": ["splash"],
                "allowedUpstreams": ["172.16.5.223"],
                "allowedDomains": ["mynew.rhwapp.org"],
                "pubkey": "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIJMockRhwDomUserKeyOnlyForUnitTest1234567 rhw-domuser",
            },
        )
        tr = self._call("rhw", "domain.transfer", {"domain": "mynew.rhwapp.org", "toPrincipal": "rhw-domuser"})
        self.assertTrue(tr["ok"])
        self.assertEqual(tr["owner"], "rhw-domuser")

        rm = self._call("rhw", "domain.remove", {"domain": "mynew.rhwapp.org", "site": "splash"})
        self.assertTrue(rm["ok"])
        self.assertNotIn("mynew.rhwapp.org", self.policy["domains"])

    def test_sudo_user_anti_spoofing(self):
        prev_test = os.environ.get("HOLYWISP_RBAC_ALLOW_NONROOT_TEST")
        prev_sudo = os.environ.get("SUDO_USER")
        os.environ["HOLYWISP_RBAC_ALLOW_NONROOT_TEST"] = "1"
        os.environ["SUDO_USER"] = "deploy-carbon"
        try:
            with self.assertRaises(PermissionError):
                rbac.resolve_caller_context("rhw", self.policy)
            with self.assertRaises(PermissionError):
                rbac.resolve_caller_context("root", self.policy)
            pname, pcfg = rbac.resolve_caller_context("carbon", self.policy)
            self.assertEqual(pname, "carbon")
            self.assertEqual(pcfg["role"], "tenant")
        finally:
            if prev_test is None:
                os.environ.pop("HOLYWISP_RBAC_ALLOW_NONROOT_TEST", None)
            else:
                os.environ["HOLYWISP_RBAC_ALLOW_NONROOT_TEST"] = prev_test
            if prev_sudo is None:
                os.environ.pop("SUDO_USER", None)
            else:
                os.environ["SUDO_USER"] = prev_sudo


if __name__ == "__main__":
    unittest.main()
