#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Create the project's development root CAs (once).

  make_ca.py <openssl executable> <directory> [--name rtoosCA3]
  make_ca.py <openssl executable> <directory> --rsa [--name rtoosOpcUaCA2]

Writes <name>.pem.crt and <name>.pem.key into <directory>; refuses to overwrite.

Profile (chosen for this project; RFC 5280 compliant, passes strict verifiers):
  key            ECDSA P-256, signatures ecdsa-with-SHA256 - the curve the device and
                 its TLS stack use anyway (no RSA anywhere in the chain)
  basicConstraints  critical, CA:TRUE, pathlen:0 (signs server certificates only)
  keyUsage       critical, keyCertSign, cRLSign
  subjectKeyIdentifier  (issued certificates get a matching authorityKeyIdentifier)
  nameConstraints  critical, permitted: DNS *.local, *.fritz.box, IPv4 10/8, 172.16/12, 192.168/16,
                 IPv6 fd00::/8 (unique local), fe80::/10 (link-local)
                 - even a leaked key cannot vouch for public names or addresses
Generations: rtoosCA (2026, IPv4 only in its constraints), rtoosCA2 (2026-12, with the IPv6
ranges) and rtoosCA3 (2026-12-15, with fritz.box: a board's name from a FRITZ!Box's DHCP;
CMakePresets.json uses it); OPC UA: rtoosOpcUaCA (.local, IPv4) and rtoosOpcUaCA2 (the profile of
rtoosCA3). A generation is never overwritten: a new one gets a new name
and becomes a new trust anchor on the PCs.
  validity       10 years
--rsa: the OPC UA CA - the same profile with an RSA-2048 key and sha256WithRSAEncryption, CN
"rto5s FCU OPC UA CA". It signs only the OPC UA application instance certificates: the OPC
Foundation's .NET stack rejects an RSA certificate with an ECDSA signature for Basic256Sha256
(BadCertificatePolicyCheckFailed), and pathlen 0 leaves no room for an RSA intermediate under the
ECDSA CA. OPC UA clients trust it next to the ECDSA CA; client certificates stay under that one.
The key is stored unencrypted (the build signs server certificates unattended);
keep the directory private.
"""
import argparse
import pathlib
import subprocess
import tempfile

CONFIG = """\
[req]
distinguished_name = dn
prompt = no
x509_extensions = v3_ca

[dn]
O = Klaus Liebler personal
CN = {cn}

[v3_ca]
basicConstraints = critical, CA:TRUE, pathlen:0
keyUsage = critical, keyCertSign, cRLSign
subjectKeyIdentifier = hash
nameConstraints = critical, permitted;DNS:local, permitted;DNS:fritz.box, permitted;IP:10.0.0.0/255.0.0.0, permitted;IP:172.16.0.0/255.240.0.0, permitted;IP:192.168.0.0/255.255.0.0, permitted;IP:fd00::/ff00::, permitted;IP:fe80::/ffc0::
"""


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("openssl")
    ap.add_argument("directory", type=pathlib.Path)
    ap.add_argument("--name", help="file name stem (default rtoosCA3, with --rsa rtoosOpcUaCA2)")
    ap.add_argument("--rsa", action="store_true", help="the OPC UA CA: RSA-2048, sha256WithRSAEncryption")
    args = ap.parse_args()
    args.name = args.name or ("rtoosOpcUaCA2" if args.rsa else "rtoosCA3")
    cn = "rto5s FCU OPC UA CA G2" if args.rsa else "rto5s FCU development CA G3"
    key_args = ["-newkey", "rsa:2048"] if args.rsa else ["-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1"]
    crt = args.directory / f"{args.name}.pem.crt"
    key = args.directory / f"{args.name}.pem.key"
    if crt.exists() or key.exists():
        raise SystemExit(f"make_ca: {crt} or {key} exists - not overwriting")
    with tempfile.TemporaryDirectory() as tmp:
        cnf = pathlib.Path(tmp) / "ca.cnf"
        cnf.write_text(CONFIG.format(cn=cn))
        subprocess.run([args.openssl, "req", "-x509", "-new", "-config", str(cnf), *key_args, "-noenc",
                        "-keyout", str(key), "-out", str(crt), "-days", "3650", "-sha256"],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    print(f"make_ca: created {crt} and {key}")


if __name__ == "__main__":
    main()
