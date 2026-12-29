# Bundled emoji

Curated subset of [Twemoji](https://github.com/jdecked/twemoji) v17.0.3 72x72 PNGs
(graphics CC-BY 4.0, code and Unicode data MIT). The licence texts are kept in the repository at
`../../licenses/Twemoji-CC-BY-4.0.txt` and `../../licenses/Twemoji-LICENSE-MIT.txt`, and ship in
the mod package under `LICENSES/twemoji/`.

`index.tsv` is the maintained list and picker order: one `<emoji sequence>\t<file key>` per line
(the key is the lowercase hex codepoints joined by `-` without U+FE0F, matching the PNG basename).
`download_twemoji.py` uses this list to fetch or re-fetch the matching PNGs from the Twemoji
jsDelivr CDN; it does not rewrite `index.tsv`, and `--check` verifies every listed key has a PNG
without touching the network:

```sh
python3 assets/emoji/download_twemoji.py --check
python3 assets/emoji/download_twemoji.py            # fetch only missing PNGs
python3 assets/emoji/download_twemoji.py --force    # re-download every listed PNG
```
