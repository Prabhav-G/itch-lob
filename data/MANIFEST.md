# Data manifest

Raw files are gitignored. Re-download them with `scripts/download_itch.sh <name>` and check the size and SHA-256 below. Newer files have no `.md5sum` on the server, so these hashes were computed locally right after download.

| File | Source | Date (from name) | Size (bytes) | SHA-256 | Downloaded |
|---|---|---|---|---|---|
| S112825-v50.txt.gz | https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/ | 2025-11-28 (half day) | 4735308661 (matches server listing) | e965ea6f9779c1b5d7b74de4549836ffe29a5f6ff64bb7894186a6f6404baaa4 | 2026-11-29 |
| S120825-v50.txt.gz | https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/ | 2025-12-08 | 8775891119 | 3e3d43c0c827b3d589eee64631b5e5401a39f9c922f29b18bad4a055eb922aa0 | 2026-12-02 |
| S120925-v50.txt.gz | https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/ | 2025-12-09 | 7929915419 | b6bf2f5dbd87445e37a58951c6119908ef0ea559ca373be80a0346ab73e14d66 | 2026-12-02 |
| S121025-v50.txt.gz | https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/ | 2025-12-10 | 11557662295 | 5a64714a79df1b5ea987b66e12d70005beeefe1cf6cea8c151d1adc842275741 | 2026-12-02 |
| S121125-v50.txt.gz | https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/ | 2025-12-11 | 10471034001 | de9058d8c600a6510ce087a000cdd3f513197688b7c8ebcc0c7baad9a6796c17 | 2026-12-02 |
| S121225-v50.txt.gz | https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/ | 2025-12-12 | 12551644054 | 46f42fb12f0e659814416713c4e22985dba1b062b0c13097ea9b5b003d612798 | 2026-12-02 |
| S121625-v50.txt.gz | https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/ | 2025-12-16 | 11686489681 | 2efb3171981f913ecfac8b1a01a79207c06fcda533a62b387b8f3f4effee6c76 | 2026-12-02 |
| S121725-v50.txt.gz | https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/ | 2025-12-17 | 12769140400 | a5cb9ec96ed6603db09b86462fd9f6096cd75018670c9f98fa69b525350b75bd | 2026-12-02 |
| S121825-v50.txt.gz | https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/ | 2025-12-18 | 11852421185 | f8e96859d228f45bc353055802cc20e14b28fa967b2c7880bab0492b17953c74 | 2026-12-02 |

The 8 research days (M5 and the VWAP run) are also listed with their filtered files in [results/raw/m5-data/manifest.csv](../results/raw/m5-data/manifest.csv); their "Downloaded" date is the UTC date recorded there.

## Derived files

Built from the raw files above and also gitignored. `scripts/m5_train_chain.sh` (train days) and `scripts/filter_day.sh <file>` (other days) rebuild the `-m5.bin` (9 research tickers) and `-ofi.csv` (per-second OFI grid) files; a rebuild should reproduce these hashes exactly. Hashed on 2026-12-02, just before the local data was deleted.

| File | Size (bytes) | SHA-256 |
|---|---|---|
| S112825-m5.bin | 794576300 | 302553a4533a61c22caf3db75152a62c67bfd9c2915dd2e346cac01f3debc116 |
| S112825-ofi.csv | 7572586 | b99a4db4bae12743ca7bd350e60eb3a2de69b4e01cff969189b62d91b23c062f |
| S120825-m5.bin | 1732386455 | fcd098812453e77d1b566319e7e81b16a521401ddfba995b2f98735fefa3f963 |
| S120825-ofi.csv | 14139750 | 892aced8945ad13a24cb72470bc1bb2743028c54ca8afbaa19cba38d2db42e22 |
| S120925-m5.bin | 1398347051 | 66f78c16cede17ed1cf63f6829cdd46d23b0adcd54cdd9cf3c6590599f6492ec |
| S120925-ofi.csv | 14099156 | 0c8be61f46faf4472474448a7585873d539d40ff4901e43f965f428917d9be77 |
| S121025-m5.bin | 2389932785 | 12239c35983ad1e5f546d7a4942419f2de568517ae875d561379b9ca9deeb3ed |
| S121025-ofi.csv | 14126682 | cbd0f25194c4c71027137e4510affac2ea8728d82cda32c9cc23e589e0f99cb9 |
| S121125-m5.bin | 2229634466 | 781d6b0f2a3306028d9688e8388872d63e60a01ea0ed3fd842674a46069b73a1 |
| S121125-ofi.csv | 14148707 | e796a4eba43de3080519633e3cad3b4410dd42df7d06eb79f31e3104a3268acc |
| S121225-m5.bin | 3161292370 | a07dc9c2ff75350eff531e529ea5170b6cdff074811a873e0e749c63446f6762 |
| S121225-ofi.csv | 14218217 | 10a46603d9c7bdb63713050c572ee35ea5bdebd108b55dd8e5a5928656ff2c1f |
| S121625-m5.bin | 2835997839 | 15a326245d11dec9097d6598d5a0b90dc58256b398488ea8e54d0fe8edc5cb86 |
| S121625-ofi.csv | 14161850 | c7611eb22680be00ac7652cbbff0a194c0e0ac97e0374ce247e31c249e8e8c58 |
| S121725-m5.bin | 3083099021 | 1d2c1c27b0d167c8af2addb134024fa1a39842e98813faa765cdc428f50b9993 |
| S121725-ofi.csv | 14211696 | f70de3e41053f00efe805eeaf67cb1ab73af54db1d1924d06528844ef4597bd6 |
| S121825-m5.bin | 2901586535 | 0e1c606caed1d7276d10f99e5ea9c0b1d503b9ab0c877d0cef6f83f544362b73 |
| S121825-ofi.csv | 14202808 | d4052b53d9489dc1cd2588e56ef3bc2ddb541ce68838475a52c34835ad88503d |
