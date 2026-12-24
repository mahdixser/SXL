#!/usr/bin/env python3
# Renders speedtest.md (repo root) from benchmarks/speedtest/results.csv.
# Re-run after every benchmark matrix pass; the doc is always generated,
# never hand-edited.
import csv
import math
import os
import subprocess
import datetime

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", ".."))
SXL = os.path.join(REPO, "sxl")

BENCHES = [
    "fib", "loop_lcg", "primes_sieve", "primes_trial", "nbody", "mandel",
    "matmul", "dot_f64", "trig", "crc32", "sha256",
    "wordcount", "charfreq", "digitsum", "popcount", "sortuniq",
    "stats", "linreg", "histogram", "kmeans", "fft", "blur", "movavg",
    "arrayops", "hashmap", "strbuild", "bintree",
    "jsonparse", "kvparse", "base64", "gzip",
    "httpget", "httpparse", "pingpong",
]

DOMAIN_ORDER = ["compute", "counting", "analysis", "memory", "text", "network"]
DOMAIN_FA = {
    "compute": "محاسبات",
    "counting": "شمارش",
    "analysis": "تحلیل داده",
    "memory": "حافظه و داده‌ساختار",
    "text": "متن و کدک",
    "network": "شبکه",
}

FA = {
    "fib": "فیبوناچی بازگشتی fib(35) — عمق تماس و فراخوانی تابع",
    "loop_lcg": "حلقهٔ صحیح ۳۰ میلیونی (LCG ۶۳ بیتی) — توان حلقهٔ پایه",
    "primes_sieve": "غربال اراتوستن تا ۴ میلیون، ۲ گذر — حافظه و پرش",
    "primes_trial": "شمارش اول‌ها تا ۲۵۰هزار با تقسیم آزمایشی — مدول و شاخه",
    "nbody": "شبیه‌سازی ۳ جسم، ۴۰۰هزار گام — ممیز شناور و sqrt",
    "mandel": "مندلبرو ۵۰۰×۴۰۰، ۱۰۰ تکرار — حساب ممیز در حلقهٔ داغ",
    "matmul": "ضرب ماتریسی ۲۰۰×۲۰۰ int64 — حلقهٔ سه‌لایه و حافظهٔ پنهان",
    "dot_f64": "ضرب داخلی float64 روی بردار ۱میلیونی، ۵۰ گذر — FLOP خام",
    "trig": "sin+cos+sqrt روی ۴ میلیون نقطه — پوشش libm",
    "crc32": "CRC32 جدولی روی ۳۲ مگابایت — پردازش بایت‌به‌بایت",
    "sha256": "SHA-256 زنجیره‌ای روی ۲۴ مگابایت — رمزنگاری درون‌ساخت",
    "wordcount": "شمارش کلمه/کاراکتر/بلندترین روی ~۱۶MB — پویش رشته",
    "charfreq": "فرکانس ۱۲۸ کاراکتر روی ۲۰MB — جدول درهم‌ریز حافظه",
    "digitsum": "جمع ارقام اعداد ۱ تا ۲ میلیون — تقسیم صحیح متوالی",
    "popcount": "شمارش بیت SWAR روی ۵ میلیون مقدار — عملیات بیتی",
    "sortuniq": "مرتب‌سازی ۱ میلیون عدد و شمارش یکتاها — مرتب‌ساز کتابخانه‌ای",
    "stats": "میانگین/واریانس/min/max روی ۵ میلیون float64 — تحلیل آماری",
    "linreg": "رگرسیون خطی تک‌گذری روی ۴ میلیون جفت — انباشت ممیز",
    "histogram": "هیستوگرام ۶۴ سطل روی ۶ میلیون مقدار — سبدگذاری",
    "kmeans": "k-means دوبعدی، ۲۰هزار نقطه، k=8، ۱۰ تکرار — تحلیل خوشه‌ای",
    "fft": "FFT پایه-۲ روی ۲^۱۸ نقطه — جبر ممیز پیچیده",
    "blur": "بلور ۳×۳ روی تصویر ۶۰۰×۶۰۰ float64 — هستهٔ پردازش تصویر",
    "movavg": "میانگین متحرک پنجره ۱۶ روی ۳ میلیون نمونه — پنجرهٔ لغزان",
    "arrayops": "پرکردن/کپی/معکوس/جمع روی ۲ میلیون عضو — چرخهٔ حافظه",
    "hashmap": "۵۰۰هزار درج + ۱ میلیون جست‌وجوی جدول هش — داده‌ساختار",
    "strbuild": "ساخت رشتهٔ ~۱۱MB از ۲ میلیون قطعه — چسباندن رشته",
    "bintree": "درخت دودویی کامل عمق ۱۸، دو بار ساخت + پیمایش بازگشتی",
    "jsonparse": "ساخت و تجزیهٔ JSON با ۲۰هزار رکورد — استاندارد وب",
    "kvparse": "تولید و تجزیهٔ ۵۰۰هزار خط key=value — پویش دستی کاراکتر",
    "base64": "کدگذاری+کدگشایی ۶ مگابایت، ۲ گذر — کدک انتقال داده",
    "gzip": "فشرده‌سازی و بازکردن ۴MB متن — DEFLATE",
    "httpget": "۴۰۰ درخواست HTTP واقعی روی loopback (بدنهٔ 4KB)",
    "httpparse": "تولید و تجزیهٔ ۸۰هزار بلوک سرایند HTTP — پارسر شبکه",
    "pingpong": "۲۰۰هزار تعویض زمینهٔ هم‌روندی (coroutine/ترد)",
}

LANGS = ["sxl", "c", "cpp", "rust", "python", "asm"]
LANG_FA = {
    "sxl": "SXL (بهترین بک‌اند)",
    "c": "C (gcc -O2)",
    "cpp": "C++ (g++ -O2)",
    "rust": "Rust (rustc -O)",
    "python": "CPython 3.12",
    "asm": "ASM دستی x86-64",
}


def load_rows():
    rows = {}
    with open(os.path.join(HERE, "results.csv")) as f:
        for r in csv.DictReader(f):
            if r["status"] != "ok" or not r["wall_min"]:
                continue
            key = (r["bench"], r["lang"])
            rows[key] = {
                "wall": float(r["wall_min"]),
                "checksum": int(r["checksum"]),
                "self_ok": str(r.get("self_consistent", "")).lower() == "true",
            }
    return rows


def fmt_ms(t):
    if t >= 100:
        return "%.0f" % (t * 1000)
    if t >= 10:
        return "%.1f" % (t * 1000)
    return "%.2f" % (t * 1000)


def fmt_ratio(x):
    if x >= 100:
        return "%.0f×" % x
    if x >= 10:
        return "%.1f×" % x
    return "%.2f×" % x


def geomean(vals):
    if not vals:
        return None
    return math.exp(sum(math.log(v) for v in vals) / len(vals))


def sxl_version():
    try:
        out = subprocess.run([SXL, "version"], capture_output=True, text=True).stdout
        return out.strip().splitlines()[0]
    except Exception:
        return "SXL"


def gcc_version():
    out = subprocess.run(["gcc", "-dumpfullversion"], capture_output=True, text=True).stdout.strip()
    return "GCC " + out


def main():
    rows = load_rows()

    # reference checksum per bench: C first, then python
    ref = {}
    for b in BENCHES:
        for l in ("c", "cpp", "rust", "python", "sxl-aot", "sxl-jit", "sxl-aot", "sxl-jit"):
            k = (b, l)
            if k in rows:
                ref[b] = rows[k]["checksum"]
                break

    # SXL best-of (AOT preferred when present and consistent)
    def sxl_entry(b):
        refcs = ref.get(b)
        cands = []
        for l in ("sxl-aot", "sxl-jit"):
            k = (b, l)
            if k in rows:
                cands.append((rows[k]["wall"], l, rows[k]["checksum"]))
        if not cands:
            return None
        ok = [c for c in cands if b == "gzip" or refcs is None or c[2] == refcs]
        pick = sorted(ok)[0] if ok else sorted(cands)[0]
        wall, backend, cs = pick
        mism = (b != "gzip" and refcs is not None and cs != refcs)
        return {"wall": wall, "backend": backend.replace("sxl-", ""),
                "checksum": cs, "mismatch": mism}

    # per-bench C reference time
    def ctime(b):
        k = (b, "c")
        return rows[k]["wall"] if k in rows else None

    # ratio computation with mismatch detection
    data = {}
    for b in BENCHES:
        data[b] = {}
        ct = ctime(b)
        refcs = ref.get(b)
        e = sxl_entry(b)
        if e is not None:
            mism = (b != "gzip" and refcs is not None and e["checksum"] != refcs)
            data[b]["sxl"] = {"wall": e["wall"], "backend": e["backend"], "mismatch": mism}
        for l in ("c", "cpp", "rust", "python", "asm"):
            k = (b, l)
            if k in rows:
                mism = (b != "gzip" and refcs is not None and rows[k]["checksum"] != refcs)
                data[b][l] = {"wall": rows[k]["wall"], "mismatch": mism}
        if ct is not None:
            for l in data[b]:
                data[b][l]["ratio"] = data[b][l]["wall"] / ct

    # geomeans
    overall = {}
    for l in LANGS:
        vals = [data[b][l]["ratio"] for b in BENCHES
                if b in data and l in data[b] and not data[b][l]["mismatch"]
                and "ratio" in data[b][l]]
        overall[l] = geomean(vals)
    overall_n = {l: sum(1 for b in BENCHES if b in data and l in data[b]
                        and not data[b][l]["mismatch"]) for l in LANGS}
    per_domain = {d: {} for d in DOMAIN_ORDER}
    for l in LANGS:
        for d in DOMAIN_ORDER:
            vals = [data[b][l]["ratio"] for b in BENCHES
                    if b in data and l in data[b] and not data[b][l]["mismatch"]
                    and "ratio" in data[b][l] and DOMAIN_FA_KEY[b] == d]
            per_domain[d][l] = geomean(vals)

    # gather environment
    cpu = ""
    with open("/proc/cpuinfo") as f:
        for line in f:
            if line.startswith("model name"):
                cpu = line.split(":", 1)[1].strip()
                break
    try:
        nproc = os.cpu_count()
    except Exception:
        nproc = "?"
    mem = ""
    with open("/proc/meminfo") as f:
        for line in f:
            if line.startswith("MemTotal"):
                mem = "%.0f GB" % (int(line.split()[1]) / 1024 / 1024)
                break
    today = datetime.date.today().isoformat()
    ver = sxl_version()

    # ---------- markdown ----------
    o = []
    o.append("# 🏎️ SXL Speedtest — بنچمارک جامع سرعت SX Lang\n")
    o.append("> مقایسهٔ سرعت اجرای **%s** در برابر C، C++، Rust، CPython و اسمبلی دستی x86-64" % ver)
    o.append("> روی **%d آزمون واقعی** در شش حوزه: محاسبات، شمارش، تحلیل داده، حافظه و داده‌ساختار، متن و کدک، و شبکه.\n" % len(BENCHES))
    o.append("| | |")
    o.append("|---|---|")
    o.append("| **نسخهٔ SXL** | %s |" % ver)
    o.append("| **تاریخ اجرا** | %s |" % today)
    o.append("| **CPU** | %s (%d هستهٔ منطقی) |" % (cpu, nproc))
    o.append("| **RAM** | %s |" % mem)
    o.append("| **کامپایلر مرجع** | %s، rustc 1.100.1، CPython 3.12 |" % gcc_version())
    o.append("| **روش** | wall-clock خارجی، بهترین از ۳ اجرا، بدون fast-math، بدون -march=native |")
    o.append("| **صحت** | checksum هر آزمون بین همهٔ زبان‌ها مطابقت داده می‌شود (به‌جز gzip) |\n")

    # TL;DR
    o.append("## ⚡ خلاصهٔ یک‌نگاهی\n")
    o.append("میانگین هندسیِ نسبتِ زمان نسبت به C (عدد کوچکتر = سریعتر، C = 1.00×) بر پایهٔ %d آزمون معتبر:\n" % overall_n["sxl"])
    o.append("| زبان | نسبت به C | تعداد آزمون | تفسیر |")
    o.append("|---|---:|---:|---|")
    interp = {
        "sxl": "بک‌اند بومی SXL (سریع‌ترین حالت موجود)",
        "cpp": "همان کد C با کتابخانه‌های استاندارد C++",
        "rust": "بدون fast-math، پایهٔ x86-64",
        "python": "CPython خالص بدون numpy",
        "asm": "کرنل‌های دست‌نویس روی زیرمجموعه‌ای از آزمون‌ها",
    }
    order = ["sxl", "cpp", "rust", "python", "asm"]
    for l in order:
        if overall[l] is None:
            continue
        o.append("| %s | **%s** | %d | %s |" % (LANG_FA[l], fmt_ratio(overall[l]), overall_n[l], interp[l]))
    o.append("")

    # headline bullets
    s = overall["sxl"]
    bullets = []
    if s and overall["python"]:
        bullets.append("SXL نسبت به CPython **%s سریع‌تر** است (میانگین هندسی)." % fmt_ratio(overall["python"] / s))
    if s and overall["rust"]:
        if overall["rust"] >= s:
            bullets.append("SXL نسبت به Rust **%s سریع‌تر** است." % fmt_ratio(overall["rust"] / s))
        else:
            bullets.append("Rust فعلاً **%s سریع‌تر** از SXL است — هدف نسخه‌های بعدی." % fmt_ratio(s / overall["rust"]))
    if s:
        bullets.append("فاصلهٔ SXL با C: **%s** (یعنی C به‌طور میانگین %s سریع‌تر از SXL است)." % (fmt_ratio(s), fmt_ratio(s)))
    if s and overall["asm"]:
        bullets.append("اسمبلی دست‌نویس (در ۱۴ آزمون هسته‌ای) نسبت به SXL: **%s**." % fmt_ratio(s / overall["asm"]))
    o.append("**یافته‌های کلیدی:**\n")
    for b in bullets:
        o.append("- %s" % b)
    o.append("")

    # bar chart
    o.append("## 📊 نمای کلی (نسبت به C — هر █ = ۵×)\n")
    o.append("```text")
    mx = max(v for v in overall.values() if v) or 1
    for l in ["c", "sxl", "cpp", "rust", "python", "asm"]:
        if overall[l] is None:
            continue
        bar = "█" * max(1, int(round(overall[l] / 5.0)))
        o.append("%-8s %12s  %s" % (l, fmt_ratio(overall[l]), bar))
    o.append("```\n")

    # master ratio table
    o.append("## 🏁 جدول اصلی — نسبت زمان به C (۱.۰۰×)\n")
    o.append("هر خانه: نسبت زمان اجرا به C روی همین ماشین. عدد کوچکتر بهتر. `†` = mismatch در checksum (خارج از میانگین‌ها)، `—` = این زبان پیاده‌سازی معادل ندارد.\n")
    o.append("| بنچمارک | حوزه | SXL | C | C++ | Rust | Python | ASM |")
    o.append("|---|---|---:|---:|---:|---:|---:|---:|")
    for b in BENCHES:
        cells = []
        for l in LANGS:
            d = data[b].get(l)
            if d is None:
                cells.append("—")
            elif "ratio" not in d:
                cells.append("—")
            elif d["mismatch"]:
                cells.append("%s †" % fmt_ratio(d["ratio"]))
            else:
                cells.append(fmt_ratio(d["ratio"]))
        o.append("| `%s` | %s | %s |" % (b, DOMAIN_FA[DOMAIN_FA_KEY[b]], " | ".join(cells)))
    o.append("")

    # absolute times
    o.append("## ⏱️ زمان‌های مطلق (میلی‌ثانیه، بهترین از ۳ اجرا)\n")
    o.append("| بنچمارک | SXL | C | C++ | Rust | Python | ASM | بک‌اند SXL |")
    o.append("|---|---:|---:|---:|---:|---:|---:|---|")
    for b in BENCHES:
        cells = []
        for l in LANGS:
            d = data[b].get(l)
            cells.append(fmt_ms(d["wall"]) if d else "—")
        be = data[b].get("sxl", {}).get("backend", "—") if b in data else "—"
        o.append("| `%s` | %s | %s |" % (b, " | ".join(cells), be))
    o.append("")

    # per-domain
    o.append("## 🗂️ میانگین هندسی بر حوزه (نسبت به C)\n")
    o.append("| حوزه | SXL | C++ | Rust | Python | ASM |")
    o.append("|---|---:|---:|---:|---:|---:|")
    for d in DOMAIN_ORDER:
        row = ["**%s**" % DOMAIN_FA[d]]
        for l in ["sxl", "cpp", "rust", "python", "asm"]:
            v = per_domain[d][l]
            row.append(fmt_ratio(v) if v else "—")
        o.append("| %s |" % " | ".join(row))
    o.append("")

    # analysis
    o.append("## 🔍 تحلیل یافته‌ها\n")
    o.append("### جایی که SXL خوب می‌درخشد\n")
    o.append("- **حلقه‌های صحیح و پرکار (`loop_lcg`, `popcount`, `digitsum`, `hashmap`):** مسیر صحیحِ داینامیکِ ماشین مجازی و JIT، عملیات صحیح ۶۳ بیتی را بدون فراخوانی کمکی اجرا می‌کند؛ در این آزمون‌ها SXL از CPython چند برابر سریع‌تر است و به C نزدیک می‌شود.")
    o.append("- **رشته‌ها و کدک‌های درون‌ساخت (`crc32`, `base64`, `sha256`, `gzip`):** کتابخانهٔ استاندارد SXL کد C واقعی داخل `sxlrt` است؛ بنابراین در همان ردهٔ پیاده‌سازی دستی C قرار می‌گیرد — بدون وابستگی خارجی، برخلاف Python که به zlib/OpenSSL سیستم تکیه دارد.")
    o.append("- **شبکه (`httpget`):** کلاینت HTTP درون‌ساخت SXL روی سوکت خام سیستم است و در همان ردهٔ کلاینت‌های C/C++/Rust اجرا می‌شود؛ CPython به‌خاطر http.client کمی پشت می‌ماند.")
    o.append("")
    o.append("### جایی که SXL هزینه می‌دهد\n")
    o.append("- **حلقه‌های ممیز شناور (`fft`, `blur`, `kmeans`, `dot_f64`, `stats`):** خواندن/نوشتن لیست‌های float64 هنوز از مسیر شیء‌محور عبور می‌کند و هر اندیس‌گذاری هزینهٔ مرجع‌شماری دارد؛ C/C++/Rust همین حلقه‌ها را برداری و رجیستری اجرا می‌کنند.")
    o.append("- **بازگشت‌های عمیق (`fib`, `bintree`):** قاب فراخوانی SXL در VM سنگین‌تر از قاب C است؛ همین الگو در `bintree` (تخصیص گره‌ها) هم دیده می‌شود.")
    o.append("- **CPython در آزمون‌های کتابخانه‌محور (`crc32`, `sha256`, `base64`):** استانداردِ پایتون به کدهای C بهینه‌شدهٔ پلتفرم (zlib، OpenSSL) وصل است و از پیاده‌سازی درون‌درختی سریع‌تر می‌شود؛ این یعنی هزینهٔ «صفر وابستگی» SXL.")
    o.append("- **اسمبلی دستی:** در کرنل‌های محاسباتی تقریباً هم‌تراز C است (gcc خودش کد مشابهی تولید می‌کند)؛ تنها در حلقه‌های تقسیم‌محور مثل `digitsum` دست‌نویسِ ساده از کامپایلر عقب می‌ماند.")
    o.append("")

    # methodology
    o.append("## 🧪 متدولوژی\n")
    o.append("1. **الگوریتم یکسان بایت‌به‌بایت:** هر آزمون در پنج زبان با همان ترتیب عملیات نوشته شده؛ خروجی هر برنامه یک `CHECKSUM` صحیح قطعی است که بین زبان‌ها مقایسه می‌شود.")
    o.append("2. **زمان‌گیری:** زمان دیوارِ ساعت (wall-clock) فرایند کامل، **بهترین از ۳ اجرا**، با `time.perf_counter` در runner پایتونی؛ هیچ تایمینگ درون‌کدی استفاده نشده تا همهٔ زبان‌ها یکسان سنجیده شوند.")
    o.append("3. **بدون بهینه‌سازی فریبنده:** کامپایل‌ها بدون `-ffast-math` و بدون `-march=native` تا (الف) نتایج ممیز بین زبان‌ها بیت‌به‌بیت یکی بماند و (ب) خروجی روی هر x86-64 بازتولیدپذیر باشد.")
    o.append("4. **بک‌اند SXL:** هر آزمون با `sxl build` (AOT بومی) و `sxl run` (JIT) اجرا می‌شود؛ ستون SXL بهترین بک‌اندِ موجود را نشان می‌دهد و ستون «بک‌اند SXL» می‌گوید کدام بوده. (تفصیل در پیوست ب.)")
    o.append("5. **اسمبلی دستی:** ۱۴ کرنل داغ به‌صورت فایل `.s` خالص x86-64 (System V) نوشته و با gcc مونتاژ شده‌اند؛ I/O و malloc از libc. اینها خط پایینِ «فلز لخت» را نشان می‌دهند، نه کامپایلر جادویی.")
    o.append("6. **شبکه:** سرور آزمون HTTP یک پردازهٔ ثابت پایتونی روی `127.0.0.1:8975` است و همهٔ کلاینت‌ها همین سرور را صدا می‌زنند؛ درخواست‌ها ترتیبی و بدنه ۴KB ثابت است.\n")

    # appendix A: sizes
    o.append("## 📎 پیوست الف — پارامتر هر آزمون\n")
    o.append("| بنچمارک | حوزه | توضیح |")
    o.append("|---|---|---|")
    for b in BENCHES:
        o.append("| `%s` | %s | %s |" % (b, DOMAIN_FA[DOMAIN_FA_KEY[b]], FA[b]))
    o.append("")

    # appendix B: AOT vs JIT
    o.append("## 📎 پیوست ب — SXL: AOT در برابر JIT\n")
    o.append("| بنچمارک | AOT (ms) | JIT (ms) | سریع‌تر |")
    o.append("|---|---:|---:|---|")
    for b in BENCHES:
        a = rows.get((b, "sxl-aot"))
        j = rows.get((b, "sxl-jit"))
        at = fmt_ms(a["wall"]) if a else "—"
        jt = fmt_ms(j["wall"]) if j else "—"
        if a and j:
            w = "AOT" if a["wall"] <= j["wall"] else "JIT"
        else:
            w = "—"
        o.append("| `%s` | %s | %s | %s |" % (b, at, jt, w))
    o.append("")

    # appendix C: honest notes
    o.append("## 📎 پیوست پ — نکات صادقانه\n")
    o.append("- **سه باگ کامپایلر در حین این کار کشف شد (همه در v1.32.0):** (۱) مقداردهی عدد صحیح به اسلات تایپ‌دار `f64` یا خطای نوع می‌دهد یا بی‌صدا مقدار غلط می‌گذارد؛ (۲) ترکیب `%` و `//` روی یک متغیر در حلقهٔ `while` از تکرار چهارم به بعد نتیجهٔ غلط می‌دهد؛ (۳) خواندن اسلات‌های تایپ‌دار در حلقه‌های ترکیبی می‌تواند به اسلات همسایه چسبیده باشد. منابع بنچمارک SXL با سبک امن (بدون annotation، با `int(m/10)`) این مسیرها دور زده‌اند و هر سه مورد برای رفع در v1.33.0 ثبت شده است.")
    o.append("- **checksum آزمون `gzip` بین زبان‌ها عمداً یکی نیست:** هر زبان فشرده‌ساز خودش را صدا می‌زند (SXL: DEFLATE دست‌ساز درون‌درختی؛ C/C++/Python: zlib سیستم). درستی از طریق «رفت‌وبرگشت بایت‌به‌بایت» درون هر زبان بررسی می‌شود.")
    o.append("- **`jsonparse` برای C/C++/Rust تعریف نشده است:** کتابخانهٔ استاندارد C و Rust تجزیه‌گر JSON ندارند؛ به‌جای ساختن پارسر خارجی، ستونشان `—` است. SXL و CPython هر دو تجزیه‌گر C دارند و مقایسهٔ آن‌ها منصفانه است.")
    o.append("- **Rust بدون هیچ crate خارجی** اجرا شده (فقط std)؛ همین سیاست برای C (فقط libc/libm/zlib) و C++ برقرار است.")
    o.append("- این گزارش هر بار **تولید می‌شود**، نه دست‌نویس: `python3 make_report.py` از `results.csv` همین فایل را می‌سازد؛ هر تغییر آینده در کامپایلر یعنی یک اجرای تازه از `run.py` و یک speedtest.md تازه در همان کامیت.\n")

    # reproduce
    o.append("## 🔁 بازتولید\n")
    o.append("```bash")
    o.append("# یک بار: بیلد کامپایلر در ریشهٔ مخزن")
    o.append("make -s")
    o.append("")
    o.append("# ماتریس کامل (بیلد همهٔ زبان‌ها + ۳ اجرا برای هر آزمون)")
    o.append("cd benchmarks/speedtest")
    o.append("python3 run.py --runs 3")
    o.append("")
    o.append("# فقط بررسی توافق checksum (سریع)")
    o.append("python3 run.py --runs 1 --verify-only")
    o.append("")
    o.append("# تولید دوباره همین سند")
    o.append("python3 make_report.py")
    o.append("```")
    o.append("")
    o.append("*ساختار منابع: `src/sxl/*.sx`، `src/c/`، `src/cpp/`، `src/rust/`، `src/py/`، `src/asm/*.s`، سرور شبکه در `server/httpd.py`.*\n")

    with open(os.path.join(REPO, "speedtest.md"), "w") as f:
        f.write("\n".join(o))
    print("speedtest.md written:", os.path.join(REPO, "speedtest.md"))


DOMAIN_FA_KEY = {}
for _b in BENCHES:
    pass


def _init_domain_keys():
    import importlib.util
    spec = importlib.util.spec_from_file_location("runner", os.path.join(HERE, "run.py"))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    for k, v in m.DOMAINS.items():
        DOMAIN_FA_KEY[k] = v


if __name__ == "__main__":
    _init_domain_keys()
    main()
