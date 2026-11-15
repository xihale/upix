# Upix Web Server Deployment (`upix.xeed.ink`)

Production deployment for `upix.xeed.ink` is managed by **Deploy Control Panel** (`deployd`) on `gx`:

- **Control Panel**: `https://deploy.xeed.ink` (site: `upix-web`)
- **GitHub Webhook**: `https://deploy.xeed.ink/webhook/github/upix-web` (`push` event)
- **Trigger Policy**: `ref_regex: ^refs/tags/web-v[0-9]+\.[0-9]+\.[0-9]+$` (stable `web-vX.Y.Z` tags only; pre-release tags such as `web-v0.2.0-beta.1` are ignored; manual deploys default to `branch: main` or an explicit tag/SHA)
- **Recipe**: `/var/lib/deployd/scripts/sites.d/upix-web` (invoked via `/var/lib/deployd/scripts/run-site` as `run_as: upix-ci`)
- **Web Root**: `/srv/upix-web` (served by Caddy with `COOP: same-origin`, `COEP: credentialless`, and `precompressed gzip`)
