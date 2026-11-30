# rekodr.app

The one-page site at https://rekodr.app: what Rekodr is, the download link and how clip sharing uses the player's own
Cloudflare storage. `public/` holds the whole site as static files; it is not part of the app build or a release.

`clips/` is the Worker behind clip links at https://c.rekodr.app: `/<bucket>/<path>` plays `rekodr/<path>` from that
bucket's r2.dev address through Cloudflare's cache, and serves only the files Rekodr puts there.

Deploy each from its folder (`site/`, then `site/clips/`) with `npx wrangler deploy`, with `CLOUDFLARE_ACCOUNT_ID`
set to the account that has the rekodr.app zone.
