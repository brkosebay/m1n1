#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
import sys, pathlib
sys.path.append(str(pathlib.Path(__file__).resolve().parents[1]))

# Only the proxy: m1n1.setup reads the ADT first, which fails on the 32-bit
# builds, and a reboot needs nothing from it.
from m1n1.proxy import *
from m1n1.proxyutils import ProxyUtils, bootstrap_port

iface = UartInterface()
p = M1N1Proxy(iface, debug=False)
bootstrap_port(iface, p)

# Clearing the PMU's panic counter needs the ADT; where it can't be read the
# reboot still goes ahead.
try:
    from m1n1.hw.pmu import PMU
    PMU(ProxyUtils(p)).reset_panic_counter()
except Exception as e:
    print(f"Not resetting the PMU panic counter: {e}", file=sys.stderr)

p.reboot()
