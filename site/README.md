# rekodr.app

The one-page site at https://rekodr.app: what Rekodr is, the download link and how clip sharing uses the player's own
Cloudflare storage. `public/` holds the whole site as static files; it is not part of the app build or a release.

`clips/` is the Worker behind clip links at https://c.rekodr.app. `/<bucket>/<id>` is a clip's page, which it builds
itself from the clip's data in that bucket (`rekodr/<id>/page.json`) with Rekodr's player (`clips/src/player.txt`,
written by the app's tests); it never passes on a page or script from a bucket. The clip, its picture and its small
copy play from the bucket's r2.dev address through Cloudflare's cache.

Both run on the Rekodr Cloudflare account, which has the rekodr.app zone; each `wrangler.toml` names it. Deploy each
from its folder (`site/clips/`, then `site/`) with `npx wrangler deploy`. Deploy `clips/` again whenever `player.txt`
changes.
