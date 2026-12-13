"""Runs one tlsfuzzer script against a server with an ECDSA P-256 certificate.

Most of tlsfuzzer's TLS 1.3 scripts offer only RSA-PSS in signature_algorithms (they are
written for a server with an RSA certificate) and would end in handshake_failure before
reaching what they test. This wrapper makes the scripts offer ecdsa_secp256r1_sha256 in
place of rsa_pss_rsae_sha256 and rsa_pss_pss_sha256; nothing else changes.

    python tlsfuzzer_ecdsa.py <script module, e.g. test_tls13_ccs> <script arguments>
(run with the tlsfuzzer checkout as the current directory)
"""
import os
import runpy
import sys

from tlslite.constants import SignatureScheme

SignatureScheme.rsa_pss_rsae_sha256 = SignatureScheme.ecdsa_secp256r1_sha256
SignatureScheme.rsa_pss_pss_sha256 = SignatureScheme.ecdsa_secp256r1_sha256

sys.path.insert(0, os.getcwd())
module = sys.argv[1]
sys.argv = [module] + sys.argv[2:]
runpy.run_module(f"tlsfuzzer._apps.{module}", run_name="__main__")
