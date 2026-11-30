# rekodr.app

The one-page site at https://rekodr.app: what Rekodr is, the download link and how clip sharing uses the player's own
Cloudflare storage. `public/` holds the whole site as static files; it is not part of the app build or a release.

Deploy from this folder with `npx wrangler deploy`, with `CLOUDFLARE_ACCOUNT_ID` set to the account that has the
rekodr.app zone.
