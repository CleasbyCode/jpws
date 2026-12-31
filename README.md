# jpws

`jpws` is a Linux command-line tool that embeds a PowerShell script in a JPEG image. The resulting file is both an image and an executable script. If you share it on X-Twitter, check the downloaded copy for changes before using it.

![Rainbow Dragon demo](https://github.com/CleasbyCode/jpws/blob/main/demo_image/rainbow_dragon_text_sine_powershell.jpg)

“Rainbow Dragon” image by [Duncan Crombie](https://x.com/theartofweb). Original `text-sine.ps1` script by [Darren Shaw](https://x.com/gierrofo).

```sh
pwsh -File demo_image/rainbow_dragon_text_sine_powershell.jpg -Music
```

See also the [web edition](https://cleasbycode.co.uk/jpws/app/) and the [experimental Rust port](https://github.com/CleasbyCode/jpws-rs).

## Security notice
> [!WARNING]
>- **Treat polyglots as executable files.** The encoder checks the JPEG and screens the script without running it. It cannot authenticate the file or determine whether the code is safe. Running it grants the code your privileges.
>- **Verify the entire file before unblocking or running it.** Check its source, compare it with a trusted copy and inspect the script and comment boundaries. Changes outside the script can expose additional code. If you cannot establish >trust, leave it blocked and do not run it.
>- **The script is public to anyone who receives the image.** Its bytes are stored in plaintext after removal of a leading UTF-8 BOM. Keep secrets and personal data out of the script.
>- For automated use, isolate decoding from sensitive data. Run as an unprivileged account in a private directory, restrict input paths and limit CPU, memory, runtime and concurrency. Rejecting symlinks still allows absolute paths and `..` >components.

## Build on Linux

- Bash and GCC 14 or newer, including its C++ standard library. The supplied build script defaults to `g++` and uses C++23.
- TurboJPEG and libjpeg development packages.
- Encoding requires no PowerShell installation. The runtime examples use PowerShell 7.2 or newer.

On Debian or Ubuntu with GCC 14 or newer available as the default compiler, start at the repository root.

```sh
sudo apt update
sudo apt install git g++ libturbojpeg0-dev libjpeg-dev

g++ --version   # confirm the reported version is 14 or newer

git clone https://github.com/CleasbyCode/jpws.git
cd jpws/src

bash ./compile_jpws.sh
sudo cp jpws /usr/bin
```

Check the compiler version before building. If you installed GCC 14 alongside an older default, use `CXX=g++-14 bash compile_jpws.sh`.

### Optional build settings

- `JPWS_NATIVE=1 bash compile_jpws.sh` adds `-march=native` and enables fused multiply-add (FMA) in the resizer when the compiler defines `__FMA__`. The binary may require host-specific CPU features. Rounding differences can change the selected dimensions, bytes and runtime. Benchmark your workloads before enabling it.
- `JPWS_OPT_SIZE=1 bash compile_jpws.sh` selects `-Os` in place of `-O3`. One GCC 14.2 Linux build shrank from 290,704 to 216,976 bytes (about 25%). Savings vary by toolchain and platform.

## Usage

```text
$ jpws

Usage: jpws <cover_image> <pwsh_script>
       jpws --info
```

With your cover saved as `src/cover.jpg`, run the following from `src`.

```sh
jpws cover.jpg pwsh_scripts/text_sine.ps1
```

The output is a new `jpws_<random-suffix>.jpg` in the current working directory. Input files are not overwritten. Output files are created with owner-only read/write permissions (`0600`), subject to the process umask.

Use a trusted, private output directory. Where supported, `jpws` stages the file anonymously with `O_TMPFILE` and publishes it through a descriptor link. Otherwise it uses a hidden `.jpws_tmp_*` file and checks inode identity before and after publication. Neither path replaces existing files.

The encoder calls `fsync` on the file before publication and on the directory afterwards. It tolerates `EINVAL` and `EOPNOTSUPP` for unsupported directory sync. Other directory sync errors, post-publication verification errors, failed staging cleanup, and standard output write failures after publication can leave a published file on disk even when the command exits with status `1`; in each case standard error names the published file.

`jpws` exits with status `0` on success (including `--info`) and status `1` on any error — including invalid arguments, rejected inputs, processing or publication failures, and standard output write failures (such as a full destination or closed pipe).

A recompression attempt can look like this.

```text
Image Status: Recompress

Chroma Subsampling [4:4:4] Mode: Fast

Quality: 90%

Dimensions: 900x604
```

Progress shows the active phase, chroma subsampling, DCT mode, quality and dimensions, and always finishes by reporting the final accepted candidate in both interactive terminals and redirected output. `Resize` indicates reduced dimensions. Interactive updates are throttled to about 100 ms apart with immediate initial and final updates. Redirected output prints periodic plain-text updates plus the final accepted candidate. On success, check the reported filename, byte count and resulting image.

Set `JPWS_STATS=1` for a `jpws-stats:` line on standard error once processing has entered the JPEG pipeline. Early argument and input errors can exit without statistics. The line includes operation counts (`inspections` counts refinement-tail embedding attempts), dimensions, output bytes and final warning status (`no` for valid refinement-embedded outputs). `first_fallback` is retained in the output format for compatibility and reports `none`.

### Demo videos

https://github.com/user-attachments/assets/cd8521b9-154b-4b30-aa78-6aa65f7228a1

https://github.com/user-attachments/assets/16652459-fa31-4247-833e-0d8516fdd400

## Input and output limits

| Item | Enforced limit or requirement |
| --- | --- |
| Cover extension | `.jpg`, `.jpeg`, or `.jfif`, case-insensitive |
| Cover file size | 134–5,242,880 bytes |
| Completed output size | At most 5 MiB (5,242,880 bytes), including the embedded profile |
| Cover dimensions | 400–8,192 pixels on each axis |
| Cover pixel count | At most 25,000,000 pixels |
| JPEG colour space | YCbCr or grayscale only. Other colour spaces, including CMYK, are rejected |
| Script extension | `.ps1`, case-insensitive |
| Script payload size | 10–9,812 bytes after removing any leading 3-byte UTF-8 BOM (up to 9,815 bytes on disk with a BOM) |
| Input file type | Regular files only. Symbolic links in any path component (intermediate or final) are rejected |

Use UTF-8 scripts, with or without a BOM. A leading UTF-8 BOM is removed before embedding. UTF-16/UTF-32 BOMs, embedded NUL bytes (such as headerless UTF-16/UTF-32 or binary data), and malformed UTF-8 byte sequences are rejected.

Quote paths containing spaces or shell metacharacters. Checks apply to the whole path, including directories. Invalid UTF-8, control characters, Unicode line and paragraph separators and bidirectional formatting controls are rejected.

### PowerShell compatibility

The JPEG prefix and `cls;` appear before your script. The encoder uses lexical checks and can miss incompatible syntax.

- It rejects recognised leading `using namespace`, `using module` and `using assembly` statements because PowerShell requires them at the start. It also conservatively rejects `using command`. Use fully qualified names where possible. `Import-Module` can load commands but cannot replace [`using module` for classes and enumerations](https://learn.microsoft.com/en-us/powershell/module/microsoft.powershell.core/about/about_using).
- It rejects recognised leading script attributes such as `[CmdletBinding()]`, `[OutputType(...)]` and attributes before a top-level `param(...)` block.
- It warns about a recognised bare leading `param(...)` and continues. Parameter binding is unreliable in this position. Remove the script-level attributes and parameter block and read switches from `$args`.

```powershell
$Music = $args -contains '-Music'
```

A `param` block inside a function (or a variable attribute such as `[ValidateRange(1,10)]$x = 5`) is unaffected by this placement restriction. Other script dependencies and compatibility requirements still apply to the machine running the image.

## How it works

PowerShell block comments delimit most of the JPEG data. The encoder starts with a clean 20-byte JFIF header, inserts the script inside an APP2 ICC profile segment, and dynamically encodes the closing comment sequence into the LSB refinement bits of the final progressive JPEG scan without corrupting the bitstream. Because the closing bytes are generated naturally from valid quantized DCT coefficients, the resulting image decodes cleanly with zero libjpeg warnings and remains stable under lossless progressive coefficient round-trips. A successful local decode still establishes compatibility with the tested decoder only.

### File layout

1. **Opening comment in JFIF APP0.** Starting at byte offset `0x0C` (12), `jpws` writes `58 54 57 0A 3C 23`, representing `XTW\n<#`. The opening `<#` starts at offset 16. Bytes 0–15 remain outside the comment.
2. **Script in APP2/ICC.** A profile segment follows the 20-byte JFIF header. Its template contains `#>cls;`, followed by the script, then `\r\n<#\r\n` to comment out the remaining JPEG data.
3. **Closing comment via Dynamic AC Refinement-Bit Embedding.** Rather than overwriting raw compressed bytes before the EOI marker (`FF D9`), `jpws` encodes the 4-byte sequence `23 3E 0D 23` (`#>\r#`, 32 bits) directly into the least-significant bits (LSBs) of quantized luminance (`Y`) AC coefficients in the final progressive scan.

#### How Dynamic AC Refinement-Bit Embedding works

In libjpeg's canonical progressive scan script (`jpeg_simple_progression` with `optimize_coding = TRUE`), the final scan is the luminance (`Y`) AC successive-approximation refinement pass (`Ss=1..63`, `Ah=1`, `Al=0`). Whenever a trailing run of 8×8 blocks contains no newly nonzero `±1` AC coefficients (and stays within JPEG's 32,767-block `EOBRUN` limit and libjpeg's internal correction-bit buffer capacity), libjpeg encodes that suffix as an `EOBRUN` symbol followed by one raw, uncompressed LSB correction bit for every `|c| >= 2` AC coefficient in those blocks, padded with `1` bits to the final byte boundary immediately before `FF D9`.

1. **Collect trailing refinement capacity within distortion bounds.** `jpws` first rejects coarsely quantised candidates whose lowest-frequency luminance AC quantisation steps exceed **16** (roughly JPEG quality below ~40, triggering high-quality recompression instead). It then walks component 0 (`Y`) blocks backwards from the end of the image, skipping completely flat blocks (`0` AC energy — including large white, solid, or letterbox bottoms exceeding 32,767 blocks) with zero modification, zeroing `±1` AC coefficients in touched trailing blocks, and collecting `|c| >= 2` AC coefficient positions (requiring at least 39 bits and targeting 48). To prevent widespread detail loss, the primary walk stops if touching blocks would modify more than **256 blocks** or more than **5%** of total luminance blocks, or zero more than **512** `±1` AC coefficients. If the primary walk runs out of budget or capacity (for example on a smooth gradient, sky, or studio-backdrop bottom made of `±1`-only blocks) and the lowest-frequency luminance AC quantisation steps are at most **6** (roughly JPEG quality 75 or higher), `jpws` restores the tentative block edits and runs a fallback walk that promotes up to **8** fine-quantised trailing `±1` coefficients per block (`Q <= 6`) to `±2`/`±3` carriers, leaving the rest of the smooth bottom untouched.
2. **Measure exact bit alignment.** Flipping the LSB of a `|c| >= 2` coefficient never changes its magnitude class or Huffman symbol counts in any scan. `jpws` zeroes all collected LSBs, probes the first collected bit (`0` vs `1`), and locates the exact byte and bit offset of the refinement stream in the encoded output.
3. **Align, check per-block distortion, and embed `#>\r#`.** `jpws` skips the remaining fractional bits to reach a byte boundary (flipping a single prefix bit if needed to break an accidental `23 3E` across the boundary), writes the 32 bits of `23 3E 0D 23` (`#>\r#`), and sets all remaining trailing refinement bits to `0`. Before accepting, it evaluates the dequantized coefficient delta of every modified 8×8 block via an exact integer fixed-point 8×8 IDCT: for the primary walk it rejects any block whose peak spatial luminance change exceeds **20** (0–255 scale) and whose perturbation RMS exceeds half of that block's existing AC energy; for the fine-quantised `±1` promotion fallback it enforces a stricter limit of **8** on low-energy blocks and **20** unconditionally. It also verifies that `23 3E 0D 23` appears at the exact expected byte offset (catching any early `EOBRUN` flush), with no premature `#>` earlier in the JPEG.
4. **Guarantee a clean PowerShell trailer.** After setting every remaining collected trailing refinement bit after `#>\r#` to `0`, `jpws` scans every byte between `#>\r#` and `FF D9` and rejects the candidate if any byte is CR (`0x0D`), LF (`0x0A`), or part of `#>` (`23 3E`). Typically those trailing bytes are `0x00` plus JPEG's final `1`-padded flush byte (`0x01`, `0x03`, `0x07`, `0x0F`, `0x1F`, `0x3F`, or `0x7F`), though an early `EOBRUN` flush (for instance from libjpeg's internal correction-bit buffer or a flat bottom exceeding 32,767 blocks) can emit a subsequent `EOBRUN` code before `FF D9`; any such non-newline, non-`#>` bytes are harmlessly absorbed by PowerShell's trailing `#` line comment through EOF.

Because the `#>\r#` bytes come directly from valid quantized DCT coefficients under standard optimized progressive coding, the output decodes with zero libjpeg warnings. Under the tested `libjpeg-turbo` encoder configuration (`jpeg_read_coefficients` → `jpeg_write_coefficients` with `optimize_coding = TRUE` and `jpeg_simple_progression`), the **compressed JPEG tables and scan data (`DQT` through `EOI`, including the embedded `#>\r#` tail)** are a byte-for-byte fixed point; a bare coefficient round-trip without marker copying regenerates an identical 20-byte JFIF `APP0` header from the parsed JFIF fields and discards `APP2` (the embedded ICC profile), while a processor that preserves `APP2` (along with `APP0`) reproduces the entire completed file byte for byte. Because bit alignment is computed dynamically per image, the old static `-alt` tail option is no longer needed and has been removed.

The tail remains inside compressed scan data because previous upload tests found that extra post-scan COM and APP2-style segments were stripped.

![JFIF layout](https://github.com/CleasbyCode/jpws/blob/main/demo_image/first_block.png)

![Image before upload](https://github.com/CleasbyCode/jpws/blob/main/demo_image/before_tweet.png)

### Cover processing

Both encoders rebuild every cover as a progressive JPEG, even when the input contains no `#>`. They apply EXIF orientation, discard source metadata and leave the original file untouched.

1. **Choose the initial path.** After header and limit checks, count compressed data across scans up to EOI, excluding headers and trailing bytes. At 1 MiB (1,048,576 bytes) or more, skip the coefficient transform and decode the original for pixel recompression. Apply orientation to the pixels as needed.
2. **For smaller scans**, first try a lossless coefficient transform where possible. This can retain grayscale or chroma subsampling. Incomplete edge blocks that prevent a perfect transform or an unsupported sampling layout trigger pixel processing instead. For example, swapping axes can turn horizontal 4×1 luma sampling into vertical 1×4 sampling. The pixel path starts at quality 97 with accurate DCT.
3. **Screen each candidate.** Require space for the profile within 5 MiB, a normalised 20-byte JFIF header and no premature `#>` in the candidate JPEG.
4. **Embed and verify the closing tail.** Run Dynamic AC Refinement-Bit Embedding on the candidate's quantized DCT coefficients, normalise the leading 20-byte JFIF header, verify the embedded JPEG still fits within the output size limit, and walk the JPEG markers to confirm that `#>` appears **exactly once** in the image data, inside the final scan's last entropy segment as `#>\r#`, with no CR or LF before `FF D9`. Candidates lacking enough usable trailing AC coefficients within the distortion limits (such as solid-colour covers, or coarsely quantised covers with smooth or flat bottoms) or colliding with `#>` in the re-encoded final scan are rejected. The first valid, warning-free candidate is accepted immediately. Search order determines preference; the encoder does not measure perceptual quality.

#### Recompression and resizing

Pixel encodes use progressive 4:4:4. At the oriented dimensions, the encoder searches from quality 97 down to 75, skipping an initial 97 encode already tested. It uses accurate DCT at 97 and 96. At lower qualities it tries fast then accurate DCT unless a large result prompts a coarse step. Size determines the quality decrement of 1, 3 or 6, shortened if needed to land on 75.

Resizing starts only if no candidate was usable at the original dimensions. Each resize uses the retained source pixels. There are at most 300 possible resize indices. If the shorter side is at most 700 pixels, index `n` removes `n` pixels from it. Otherwise indices 1 through 300 span a one-pixel reduction through the 400-pixel floor. The other side scales proportionally with rounding to the nearest pixel.

Quality at one-based index `n` is `97 - 2 × floor((n - 1) / 15)`. Steps of 1, 4, 10 or 24 can skip indices, so a quality level may get fewer than 15 encodes. The last step shortens as needed to reach the floor. The search stops as soon as a candidate embeds cleanly and passes all checks.

#### Processing budget

By default, `jpws` enforces a weighted pixel-work budget of **2,000,000,000 pixel-operations** to bound repeated decode/encode/resize/embedding work on pathological covers.

Use `JPWS_MAX_PIXEL_WORK` to override the limit or set it to zero to disable it.

```sh
JPWS_MAX_PIXEL_WORK=250000000 ./jpws cover.jpg pwsh_scripts/text_sine.ps1
JPWS_MAX_PIXEL_WORK=0 ./jpws cover.jpg pwsh_scripts/text_sine.ps1
```

Each pixel decode, orient, lossless transform, encode, or candidate refinement-tail embedding attempt charges its pixel count. Each resize additionally charges its source and destination pixel counts. The single final full-pixel decode runs outside this search budget. If the next operation would exceed the configured budget, the program exits without saving output. CPU costs vary by operation, so the budget cannot enforce a wall-clock timeout.

### Final validation

The encoder verifies that the processed cover carries a valid embedded closing tail, assembles the image and ICC profile, and writes the opening JFIF comment. It then asks libjpeg to decode every scanline into pixels, including inverse DCT, upsampling and colour conversion where applicable.

Any fatal final decode error **or** recoverable libjpeg decoding warning prevents saving. Warning-free output is enforced as a hard invariant, though local validation cannot guarantee how an external online service will process the file.

## Sharing on X-Twitter

In observed uploads, X-Twitter's full-size image pipeline preserves the early JFIF comment and APP2/ICC profile, strips extra post-scan metadata segments, and runs a lossless progressive `libjpeg` coefficient round-trip on eligible progressive JPEGs. Previously, raw tail-byte overwrites could be broken or dropped during that round-trip (which required a manual `-alt` workaround). With Dynamic AC Refinement-Bit Embedding, the `#>\r#` tail is encoded in the actual DCT coefficients themselves and survives that lossless coefficient round-trip byte for byte, so `-alt` has been removed. Platform processing can still change at any time, so always verify downloaded copies.

To check a particular result, follow these steps.

1. Generate the output and inspect it locally.
2. Post it to X-Twitter and wait a minute or two for X-Twitter to finish processing the full-size variant.
3. **Click the posted image twice before saving or copying its image address:** the first click opens the lightbox (often a resized medium preview), and the second click maximises the image to full size. Do not save after only the first click.
4. Obtain the original-size variant where available (`name=orig` or `name=large`), rather than a preview or a URL requesting `name=medium`.
5. Compare the download with your trusted local output using `cmp` or a trusted digest. If it differs, inspect the entire file, including the script and comment boundaries, before considering execution.

> [!IMPORTANT]
> **X-Twitter browser-caching quirk (X-Twitter only; does not affect Bluesky):** If you save the image after only the first click (medium size), the browser/X-Twitter can remain stuck serving that cached medium copy even after clicking a second time to maximise it. Always click twice to maximise *before* saving for the first time. If you accidentally saved the medium copy first, hard-refresh the page and click twice before saving again, or copy the image address and ensure the query parameter is `name=orig` (or `name=large`).

Maximising the image helps avoid a preview, but does not prove that the downloaded file is original or that its payload survived. Verify the result after download.

If a cover still fails to survive unchanged (for example due to platform-side resizing or recompression), change the cover, crop or scale it, or re-save it with different compression before trying again. Repeating identical inputs and settings with the same build produces identical image bytes; only the random output filename changes.

## Downloading and running an embedded script

These examples use PowerShell 7.2 or newer. The Linux CLI tests exercise a harmless fixture when `pwsh` is installed. Compatibility with other versions and Windows PowerShell 5.1 is unverified.

> **Leading header error.** On Linux with PowerShell 7.5.4, the interpreter treated bytes 0–15 before the opening comment as a command. It recorded one non-terminating `CommandNotFoundException` on standard error and in `$Error` before running `cls;` and the script. Clearing the screen can hide the message. Behaviour may differ with the host and error settings. Investigate unexpected commands or errors before proceeding.

### Download (X-Twitter)

Use a fresh directory and the intended original-size image URL. Wait a minute or two after posting so X-Twitter finishes processing the full-size variant. To save the full-size image or get its link from X-Twitter, **click the image in the post once to open it, then click it a second time to maximise it** before saving or right-clicking and selecting '*Copy image address*' (do not save after only the first click, as the browser may keep saving the smaller cached preview even after maximising; if using a copied URL, confirm it uses `name=orig` or `name=large` rather than `name=medium`). In Bash on Linux with `wget` installed, download the image as follows.

```bash
read -r -p 'Original-size image URL: ' image_url
wget -O downloaded.jpg -- "$image_url"
```

On Windows, use a PowerShell session. Since PowerShell 7.2, [`pwsh -File` requires a `.ps1` filename on Windows](https://learn.microsoft.com/en-us/powershell/module/microsoft.powershell.core/about/about_pwsh?view=powershell-7.5).

```powershell
$imageUrl = Read-Host 'Original-size image URL'
Invoke-WebRequest -Uri $imageUrl -OutFile .\downloaded.ps1 -ErrorAction Stop
```

If you already saved the image manually, use `Rename-Item -LiteralPath .\downloaded.jpg -NewName downloaded.ps1` instead.

### Verify before running

Stop if the download failed. Compare the entire file with a trusted original. For example, compute its SHA-256 digest with `sha256sum downloaded.jpg` on Linux or `Get-FileHash -LiteralPath .\downloaded.ps1 -Algorithm SHA256` in PowerShell. Check against a digest obtained independently from a trusted source. A digest alone cannot establish safety. Review the embedded script and surrounding bytes. Leave unverified files blocked and do not execute them.

On Windows, if a reviewed, trusted file carries a download mark, follow your organisation's policy. [`Unblock-File`](https://learn.microsoft.com/en-us/powershell/module/microsoft.powershell.utility/unblock-file?view=powershell-7.5) removes that mark and leaves execution policy unchanged. Use it only when necessary and permitted.

```powershell
Unblock-File -LiteralPath .\downloaded.ps1
```

### Run a trusted file

On Linux, `pwsh` accepts the JPEG extension.

```sh
pwsh -File ./downloaded.jpg
```

On Windows, use PowerShell 7 and the reviewed `.ps1` file.

```powershell
pwsh -File .\downloaded.ps1
```

Append any script arguments after the filename.  

## Sharing on Bluesky

If the output image created by ***jpws*** does not exceed 2,000,000 Bytes (1.9MB), then you can also share the image on the Bluesky platform.  

> [!IMPORTANT]
> For ****Bluesky*** recovery, download the **original uploaded image** using the link supplied by `src/bsky/create_bsky_post.py`. The script uploads the image byte for byte, preserving its embedded data on the account's Personal Data Server (PDS).
>
> Saving the image displayed by Bluesky downloads a processed CDN copy.
>
> Use `--original-link-in-post` to include a clickable original-image download link in the post body, or `--original-link-in-alt` to include it in the image's alt text. 

Use [create_bsky_post.py](src/bsky/create_bsky_post.py) to upload the original bytes. Other clients may process the file before upload. The helper links to the [original blob](https://atproto.com/specs/blob) on the account’s Personal Data Server (PDS). 

Install Python 3.11+ with pip and venv (on Debian-based systems, `sudo apt install python3 python3-pip python3-venv curl`). The optional receipt command uses curl and Python 3 to verify the original.  

You need to create a Bluesky [app password](https://bsky.app/settings/app-passwords) to use with the python script. 

When prompted for the JPEG path, enter the filename displayed by jpws's output image filename.

```sh
python3 -m venv .venv
source .venv/bin/activate
python -m pip install -r src/bsky/requirements.txt
read -rp 'JPEG path: ' image

export ATP_AUTH_HANDLE='your-handle.bsky.social'
read -rsp 'Bluesky app password: ' ATP_AUTH_PASSWORD && printf '\n' && export ATP_AUTH_PASSWORD

python3 src/bsky/create_bsky_post.py "Your post body text here..." \
    --image "$image" \
    --alt-text "Description of the image here..." \
    --original-link-in-post

unset ATP_AUTH_PASSWORD
```

With `--original-link-in-post`, the script preserves any non-empty post text, adds a blank line when text is present, and appends:

```text
Use the following link to download this JPG image: <original-image URL>
```

The format label is `PNG`, `JPG`, `Webp`, or `GIF`, detected from the validated image contents rather than its filename. For a `jpws` output image, this is `JPG`.

The URL is marked as a **clickable link** in the published post, so viewers can open it directly. The script obtains the image CID during upload and constructs the link before creating the post; the original becomes publicly downloadable when the post references it.

The complete post, including the link, must fit the **300-grapheme and 3,000-byte limits**. The helper restricts `--original-link-in-post` to one image and rejects multiple images before login or upload. It checks both limits locally before login and again with the actual link after upload. Shorten the text or use the alt-text option if necessary.

To place the link in the image's alt text, replace `--original-link-in-post` with **`--original-link-in-alt`**. This preserves your description and appends a blank line, `Original image with embedded data:`, and the URL. Viewers can copy the URL from the alt text; whether it is clickable depends on their client. The combined description and link must fit the script's **2,000-character alt-text limit**, otherwise it stops before publishing and asks you to shorten the description.

Both options require `--image`, can be used together on a single-image post, and work with images accompanying a quoted post. For multiple images (up to four), use `--original-link-in-alt` instead: repeat `--image` and supply one `--alt-text` per image if using alt text. Each image receives its own original download link in attachment order. Without either link option, the script still prints the download links and any available curl commands in the terminal, but does not add them to the post or alt text.

The helper sends `Creating post:` to standard error. After a successful image post, standard output contains the post’s `uri` and `cid` as JSON, followed by download links and any available curl commands. If you capture standard output, parse the JSON separately from the instructions. Here is an example with `--original-link-in-post` and a placeholder URL.

```text
Important: Use the following URL to download the image from Bluesky (This link will also appear in the image post text on Bluesky):

<original-image URL>

Alternative download option using curl:

<complete curl and Python 3 verification pipeline from your receipt>

```

The helper offers this command only when it can verify a public HTTPS destination. Copy the complete pipeline from your own receipt. It pins a checked address, refuses redirects and verifies the image against its CID before writing a new file. The generated filename uses eight random digits and a validated extension (`.jpg`, `.png`, `.webp` or `.gif`). The helper never runs curl or includes its instructions in the post.

The printed post CID identifies the post record, **not the image**. Use the complete download link supplied by the script. It has this form:

```text
<PDS>/xrpc/com.atproto.sync.getBlob?did=<account-DID>&cid=<image-CID>
```

The helper checks the advertised PDS endpoint and falls back to the configured upload service.  

No Bluesky login is required for the public download. If the browser saves the file under its CID **without an extension**, there is no need to rename it for ***Linux***. If you want to save it with an extension, right-click the image link in the Bluesky post and select "Save as...", you can then give it a new name and correct extension. You will need to do this for ***Windows*** and give it a ***.ps1*** extension.

Keep the post available: deleting it can make the original blob unavailable even if a processed CDN copy remains cached. Downloading the original preserves what was uploaded; it cannot restore metadata already removed before upload. Only use the provided link to download the image.

For extraction, run the following command on the downloaded image filename.  

```console
pwsh -File ./your_dowloaded_image_file <arguments>
```

See the [helper README](src/bsky/README.md) for multiple images, replies, quote posts, link cards and validation details.

### Published demos

These Linux examples assume you have independently verified the published images. Their embedded scripts may differ from the local sources. The current `src/pwsh_scripts/matrix_rain.ps1` (8,835 bytes) and `game_of_life.ps1` (9,668 bytes) fit within the 9,812-byte payload limit. The commented versions, `matrix_rain_comments.ps1` (13,126 bytes) and `game_of_life_comments.ps1` (14,689 bytes), exceed it and cannot be embedded as supplied.

The local `text_sine.ps1` (6,222 bytes) also fits. On Linux and macOS it requires PowerShell 7.2 or newer. Its optional `-Music` switch streams remote audio and requires `mpv` or `cvlc` on PATH there.

Rainbow Dragon

```sh
pwsh -File demo_image/rainbow_dragon_text_sine_powershell.jpg -Music
```

Matrix Rain supports optional music on Linux.

```sh
pwsh -File demo_image/matrix_rain_powershell.jpg -Music
```

![Matrix Rain demo](https://github.com/CleasbyCode/jpws/blob/main/demo_image/matrix_rain_powershell.jpg)

Conway's Game of Life takes the board width, board height, step count and optional `-Sound` switch.

```sh
pwsh -File demo_image/game_of_life_powershell.jpg 200 60 1000 -Sound
```

![Game of Life demo](https://github.com/CleasbyCode/jpws/blob/main/demo_image/game_of_life_powershell.jpg)

## Tests

Run the suites from `src`.

```sh
bash tests/run_unit_tests.sh
bash tests/run_cli_tests.sh
bash tests/run_golden_tests.sh
bash tests/run_benchmarks.sh       # add --large to include a 5000x5000 (25 MP) cover
```

All three correctness suites require the build dependencies and standard Linux shell utilities. The CLI, golden, and benchmark suites also require Python 3 (benchmarks also use Pillow). The CLI suite uses `mkfifo` and `timeout`, and the golden suite requires `ffmpeg`. Installing `pwsh` enables the CLI suite's optional PowerShell parser checks as well as a harmless execution regression test (checking stdout, stderr, and exit status independently).

- Unit tests build with AddressSanitizer and UndefinedBehaviorSanitizer, covering bounds, orientation, profile lengths, optional work limits, and tail safety. If LeakSanitizer is unavailable in the environment, the runner retries with leak detection disabled.
- CLI tests cover argument/file handling, script-size boundaries, profile layout, and redirected progress output.
- Golden tests check both stored fixtures and freshly generated outputs using structural checks and independent JPEG decoders.

The scripts build current sources in temporary directories by default. `JPWS` can select a binary for CLI tests, and `JPWS_BIN` can select one for golden integration tests. `bash tests/run_golden_tests.sh --verify-only` checks stored golden fixtures without generating new outputs, but still builds the independent JPEG checker.

These suites test local behaviour. They do not upload images or establish current X-Twitter compatibility.

## Third-party libraries

- [`stb_image_resize2`](https://github.com/nothings/stb_image_resize), by Jeff Roberts (v2) and Jorge L Rodriguez. The vendored header at `src/stb_image/include/stb_image_resize2.h` is a **trimmed subset of version 2.50**, retaining only the 3-channel RGB 8-bit sRGB (`STBIR_RGB` + `STBIR_TYPE_UINT8_SRGB`), clamped-edge, single-split Mitchell downsampling gather path (`1 <= output < input <= 8192` and vertical gather filter width `<= 128`, about a 32:1 vertical downscale limit; bit-identical to upstream v2.50 on all supported inputs). See [the bundled license](src/stb_image/LICENSE.md).
- [libjpeg-turbo](https://github.com/libjpeg-turbo/libjpeg-turbo), providing the TurboJPEG and libjpeg APIs via maintained system packages. See its [license](https://github.com/libjpeg-turbo/libjpeg-turbo/blob/main/LICENSE.md).

Keep distribution `libturbojpeg0-dev` / `libjpeg-dev` packages up to date for security fixes. When updating `stb_image_resize2.h` from upstream `nothings/stb_image_resize`, do not blindly overwrite it with the full upstream header — re-apply the `jpws` subset trim (or deliberately opt back into the full header), keep `rust_port/src/stb_image/include/stb_image_resize2.h` byte-identical (checked by the unit suites), record the new version number here and in the Rust README, verify that `compile_jpws.sh` produces a working executable with mode `0755`, and run the unit, CLI, golden and [Rust parity suites](rust_port/README.md#tests-and-parity).

This software is based in part on the work of the Independent JPEG Group.
