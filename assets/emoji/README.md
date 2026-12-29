# Bundled emoji

Full standard emoji set from [Twemoji](https://github.com/jdecked/twemoji) v17.0.3 72x72 PNGs
(graphics CC-BY 4.0, code and Unicode data MIT), including skin tones, country and subdivision
flags, keycap sequences, ZWJ sequences and emoji tag sequences. The licence texts are kept in the
repository at `../../licenses/Twemoji-CC-BY-4.0.txt` and
`../../licenses/Twemoji-LICENSE-MIT.txt`, and ship in the mod package under `LICENSES/twemoji/`.

`index.tsv` is the maintained list and picker order: one `<emoji sequence>\t<file key>` per line.
The first entries preserve the original curated picker order; the remaining Twemoji keys that
correspond to Unicode `emoji-test.txt` entries follow. The key is the normalized lowercase hex
codepoints joined by `-` with every U+FE0F removed, matching the PNG basename
(`<key>.png`); the sequence column keeps U+FE0F where Unicode specifies it.

`names.tsv` lists one `<file key>\t<shortcode>` per `index.tsv` entry in the same order.
Shortcodes are lowercase ASCII (`a-z0-9_`, at most 48 characters) taken from iamcal emoji-data
short names (hyphens/spaces normalized to `_`) with a fallback derived from the Unicode emoji
name; the helper uses them for notification toasts.

`download_twemoji.py` uses `index.tsv` to fetch or re-fetch the matching PNGs from the Twemoji
jsDelivr CDN, translating normalized keys back to the upstream Twemoji filenames (including the
U+FE0F segments kept in ZWJ sequence filenames). It does not rewrite `index.tsv`, and `--check`
verifies every listed key has a PNG without touching the network:

```sh
python3 assets/emoji/download_twemoji.py --check
python3 assets/emoji/download_twemoji.py            # fetch only missing PNGs
python3 assets/emoji/download_twemoji.py --force    # re-download every listed PNG
```
