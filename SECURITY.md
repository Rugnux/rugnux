# Security policy

## Supported versions

Security fixes are made in the latest release only. They are published as a new release and not backported.

## Reporting a vulnerability

Please do not open a public issue. Use **Security** > **Report a vulnerability** on the repository page; the report is
visible only to you and the maintainers. It helps to include the program and its version, and the steps or the file that
show the problem. Please do not attach data that is not yours to share.

Jungfraujoch is maintained by a small team. We read every report and will tell you what we intend to do, but cannot
promise a time. Please give us the chance to release a fix before you publish details.

## What the programs assume

- `jfjoch_broker` and `jfjoch_writer` run inside a closed facility network. They must not be reachable from the internet.
- Whoever may control the FPGA card is trusted with all data measured on it.
- `rugnux` and `jfjoch_viewer` run with the rights of an ordinary user.

[docs/SECURITY.md](docs/SECURITY.md) describes how to set up an installation, and what is protected and what is not.
