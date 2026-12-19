#!/usr/bin/env bash
# Publish sanitized live Proxmox host and LXC container metrics to edge:/var/lib/holywisp/ct-metrics.json.
set -euo pipefail
OUT_JSON="/var/lib/divide-ct-metrics.json"

python3 - "$OUT_JSON" <<'PY'
import datetime, json, os, subprocess

out_path = sys_out = __import__("sys").argv[1]

def run_json(cmd):
    p = subprocess.run(cmd, check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    return json.loads(p.stdout)

node_status = run_json(["pvesh", "get", "/nodes/divide/status", "--output-format", "json"])
lxcs = run_json(["pvesh", "get", "/nodes/divide/lxc", "--output-format", "json"])

mem = node_status.get("memory") or {}
root = node_status.get("rootfs") or {}
loadavg = node_status.get("loadavg") or []

containers_by_id = {}
container_list = []
for c in sorted(lxcs, key=lambda x: int(x.get("vmid", 0))):
    vmid = int(c.get("vmid", 0))
    cpu_pct = round(float(c.get("cpu") or 0.0) * 100.0, 2)
    mem_used_mb = round(float(c.get("mem") or 0.0) / (1024 * 1024), 1)
    mem_max_mb = round(float(c.get("maxmem") or 0.0) / (1024 * 1024), 1)
    swap_used_mb = round(float(c.get("swap") or 0.0) / (1024 * 1024), 1)
    swap_max_mb = round(float(c.get("maxswap") or 0.0) / (1024 * 1024), 1)
    disk_used_gb = round(float(c.get("disk") or 0.0) / (1024 ** 3), 2)
    disk_max_gb = round(float(c.get("maxdisk") or 0.0) / (1024 ** 3), 2)
    tags_raw = c.get("tags") or ""
    tags = [t.strip() for t in tags_raw.split(";") if t.strip()]
    item = {
        "vmid": vmid,
        "name": c.get("name"),
        "status": c.get("status"),
        "tags": tags,
        "cpus": int(c.get("cpus") or 0),
        "cpuPct": cpu_pct,
        "memUsedMB": mem_used_mb,
        "memMaxMB": mem_max_mb,
        "swapUsedMB": swap_used_mb,
        "swapMaxMB": swap_max_mb,
        "diskUsedGB": disk_used_gb,
        "diskMaxGB": disk_max_gb,
        "diskUsedBytes": int(c.get("disk") or 0),
        "diskMaxBytes": int(c.get("maxdisk") or 0),
        "netInBytes": int(c.get("netin") or 0),
        "netOutBytes": int(c.get("netout") or 0),
        "diskReadBytes": int(c.get("diskread") or 0),
        "diskWriteBytes": int(c.get("diskwrite") or 0),
        "uptimeSec": int(c.get("uptime") or 0),
        "psi": {
            "cpuSome": c.get("pressurecpusome"),
            "cpuFull": c.get("pressurecpufull"),
            "ioSome": c.get("pressureiosome"),
            "ioFull": c.get("pressureiofull"),
            "memSome": c.get("pressurememorysome"),
            "memFull": c.get("pressurememoryfull"),
        },
    }
    container_list.append(item)
    containers_by_id[str(vmid)] = item

payload = {
    "schemaVersion": 1,
    "generatedAt": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    "node": "divide",
    "host": {
        "cpuPct": round(float(node_status.get("cpu") or 0.0) * 100.0, 2),
        "loadavg": [str(x) for x in loadavg],
        "memUsedMB": round(float(mem.get("used") or 0.0) / (1024 * 1024), 1),
        "memTotalMB": round(float(mem.get("total") or 0.0) / (1024 * 1024), 1),
        "rootUsedGB": round(float(root.get("used") or 0.0) / (1024 ** 3), 2),
        "rootTotalGB": round(float(root.get("total") or 0.0) / (1024 ** 3), 2),
        "uptimeSec": int(node_status.get("uptime") or 0),
    },
    "containers": containers_by_id,
    "containerList": container_list,
}

tmp = out_path + ".tmp"
fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
try:
    os.write(fd, (json.dumps(payload, indent=2) + "\n").encode("utf-8"))
finally:
    os.close(fd)
os.replace(tmp, out_path)
PY

if pct status 201 2>/dev/null | grep -q "status: running"; then
	pct exec 201 -- install -d -m 0755 /var/lib/holywisp
	pct push 201 "$OUT_JSON" /var/lib/holywisp/ct-metrics.json.tmp --perms 0644
	pct exec 201 -- mv -f /var/lib/holywisp/ct-metrics.json.tmp /var/lib/holywisp/ct-metrics.json
fi
