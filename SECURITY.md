# Security Policy

## Supported Versions

Security and stability fixes are shipped on the latest release tag (`v1.5.x`).

## Credential & Token Safety

- Never commit `/data/pscordia/config.json`, Discord tokens, or session logs containing credentials to this repository.
- PSCordia stores your session token locally on your PS4 at `/data/pscordia/config.json` and never transmits it to third-party servers (only directly to Discord's official endpoints or your own configured `proxy_url`).
- Pull Requests are required for all changes to `main`, and automated PS4 CI builds must pass before merging.

## Reporting a Vulnerability

If you find a security issue (such as token leakage in logs or local HTTP/IPC exposure), please open a private security advisory on GitHub or report it via Issues without posting any real tokens or personal credentials.
