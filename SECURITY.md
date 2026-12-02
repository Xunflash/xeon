# Security Policy

## Reporting a Vulnerability

If you discover a security vulnerability in Xeon (such as a compositor crash with privilege implications, screen-lock bypass, memory safety bug, or GPU resource use-after-free), please report it privately rather than opening a public issue:

1. Open a private vulnerability report using **GitHub Security Advisories** on this repository (`Security` → `Advisories` → `Report a vulnerability`).
2. Include steps to reproduce, your `xeon -v` output, GPU/driver details, and any relevant AddressSanitizer/UBSan or backtrace logs.

We aim to acknowledge reports within 72 hours and coordinate a fix before public disclosure.

## Upstream Vulnerabilities

Because Xeon builds on [labwc](https://github.com/labwc/labwc) and [wlroots](https://gitlab.freedesktop.org/wlroots/wlroots), vulnerabilities affecting upstream code may also be coordinated with those projects where appropriate.
