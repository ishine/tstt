"""Indian-accented English benchmark: WER of a tstt model on AI4Bharat's Svarah test set.

  python tools/bench_svarah.py prep                         download Svarah and write data/svarah/{wav/,svarah.tsv}
  python tools/bench_svarah.py run   MODEL.tstt [tstt flags...] [--jobs 8] [--limit N]   transcribe, print WER
  python tools/bench_svarah.py score HYPS.tsv               score any "id<TAB>text" file (e.g. another engine)

Svarah (https://huggingface.co/datasets/ai4bharat/Svarah, CC-BY-4.0): 9.6 h of English read and spontaneous speech
from 117 speakers across India, 6,656 clips of up to 30 s. The dataset is gated: accept its terms on Hugging Face and
log in with `hf auth login` before `prep`.

Scoring is the same as tools/bench.py: corpus-level WER (total edits / total reference words) after Whisper's
EnglishTextNormalizer (the normalizer of the Open ASR leaderboard) on both reference and hypothesis, plus a breakdown
by the speaker's first language. Clips whose reference normalizes to nothing are skipped.
Needs: hf (huggingface_hub CLI), pyarrow, jiwer, whisper-normalizer.
"""
import collections, io, os, subprocess, sys, time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
D = os.path.join(ROOT, "data/svarah")
TSV = os.path.join(D, "svarah.tsv")


def prep():
    import pyarrow.parquet as pq
    raw = os.path.join(D, "raw")
    subprocess.run(["hf", "download", "ai4bharat/Svarah", "--repo-type", "dataset", "--local-dir", raw], check=True)
    os.makedirs(os.path.join(D, "wav"), exist_ok=True)
    rows = []
    for name in sorted(os.listdir(os.path.join(raw, "data"))):
        if not name.endswith(".parquet"):
            continue
        for r in pq.read_table(os.path.join(raw, "data", name)).to_pylist():
            a = r["audio_filepath"]  # 16 kHz mono PCM16 WAV bytes
            uid = os.path.splitext(os.path.basename(a["path"]))[0]
            wav = os.path.join(D, "wav", uid + ".wav")
            if not os.path.exists(wav):
                with open(wav, "wb") as f:
                    f.write(a["bytes"])
            text = " ".join(r["text"].split())  # the references contain stray tabs / CRs
            rows.append((uid, wav, f"{r['duration']:.4f}", text, r["primary_language"] or "?"))
    with open(TSV, "w", newline="\n") as f:
        for r in rows:
            f.write("\t".join(r) + "\n")
    print(f"{len(rows)} clips, {sum(float(r[2]) for r in rows) / 3600:.2f} h -> {TSV}")


def read_refs():
    refs = {}
    with open(TSV, newline="\n") as f:
        for line in f:
            uid, wav, dur, text, lang = line.rstrip("\n").split("\t")
            refs[uid] = (wav, float(dur), text, lang)
    return refs


def score(hyp_path, only=None):
    import jiwer
    from whisper_normalizer.english import EnglishTextNormalizer
    norm = EnglishTextNormalizer()
    refs = read_refs()
    hyp = {}
    with open(hyp_path, newline="\n") as f:
        for line in f:
            p = line.rstrip("\n").split("\t", 1)
            hyp[p[0]] = p[1] if len(p) > 1 else ""
    ids = [u for u in refs if norm(refs[u][2]).strip() and (only is None or u in only)]
    R = [norm(refs[u][2]) for u in ids]
    H = [norm(hyp.get(u, "")) for u in ids]
    o = jiwer.process_words(R, H)
    n = o.hits + o.substitutions + o.deletions
    missing = sum(u not in hyp for u in ids)
    print(f"WER {100 * (o.substitutions + o.deletions + o.insertions) / n:.2f}%  ({len(ids)} clips, {n} words, "
          f"sub {o.substitutions} del {o.deletions} ins {o.insertions}, missing hypotheses {missing})")
    by = collections.defaultdict(lambda: ([], []))
    for u, r, h in zip(ids, R, H):
        by[refs[u][3]][0].append(r)
        by[refs[u][3]][1].append(h)
    top = sorted(by.items(), key=lambda kv: -len(kv[1][0]))[:10]
    print("by first language: " + ", ".join(f"{k} {100 * jiwer.wer(r, h):.1f}" for k, (r, h) in top))


def run(argv):
    opts = {"--jobs": 8, "--limit": 0}  # --limit N: only the first N clips (a quick check, not a result)
    for k in opts:
        if k in argv:
            i = argv.index(k)
            opts[k] = int(argv[i + 1])
            del argv[i:i + 2]
    jobs, limit = opts["--jobs"], opts["--limit"]
    model, flags = argv[0], argv[1:]
    exe = os.path.join(ROOT, "build/tstt")
    refs = read_refs()
    if limit:
        refs = dict(list(refs.items())[:limit])
    out_dir = os.path.join(ROOT, "results/svarah")
    os.makedirs(out_dir, exist_ok=True)
    tag = os.path.basename(model).replace(".tstt", "") + "".join("_" + f.strip("-") for f in flags)
    shards = []
    for j in range(jobs):
        p = os.path.join(out_dir, f"{tag}.shard{j}.tsv")
        with open(p, "w", newline="\n") as f:
            for k, (uid, (wav, _, _, _)) in enumerate(refs.items()):
                if k % jobs == j:
                    f.write(f"{uid}\t{wav}\n")
        shards.append(p)
    t0 = time.time()
    procs = [subprocess.Popen([exe, "-m", model, *flags, "-l", s], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                              text=True) for s in shards]
    outs = [p.communicate()[0] for p in procs]
    if any(p.returncode for p in procs):
        sys.exit("tstt failed on a shard")
    hyp_path = os.path.join(out_dir, f"{tag}.hyp.tsv")
    with open(hyp_path, "w", newline="\n") as f:
        f.write("".join(outs))
    for s in shards:
        os.remove(s)
    audio = sum(r[1] for r in refs.values())
    print(f"{tag}: {audio / 3600:.2f} h of audio in {time.time() - t0:.0f} s wall ({jobs} single-thread jobs)")
    score(hyp_path, set(refs) if limit else None)


if __name__ == "__main__":
    if len(sys.argv) < 2 or sys.argv[1] not in ("prep", "run", "score"):
        sys.exit(__doc__)
    {"prep": lambda: prep(), "run": lambda: run(sys.argv[2:]), "score": lambda: score(sys.argv[2])}[sys.argv[1]]()
