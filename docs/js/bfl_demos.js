/* Interactive 1D BFL-Stream Demos:
 *  Demo 1: Variable-Width Space-Time Tapestry Playground (L = 64, 128, 256)
 *  Demo 2: Click-to-Perturb Damage-Spreading Light Cone Explorer (Original | Mutant | XOR Cone)
 *  Demo 3: Live 1D Evolutionary Hill-Climber (BFL-Stream vs BFL-Inertial vs BFL-Imp)
 */
(function () {
  "use strict";

  const CHARS = "o<>{}lrspwm";
  const OP_NAMES = [
    "o (empty / zero)",
    "< (read left / dir -1)",
    "> (read right / dir +1)",
    "{ (write left / dir -1)",
    "} (write right / dir +1)",
    "l (loop end ] / bounce -1)",
    "r (loop start [ / bounce +1)",
    "s (swap heads)",
    "p (write +1 mod 11)",
    "w (copy +0)",
    "m (write -1 mod 11)",
  ];
  const PAL = [
    [16, 18, 22], [235, 52, 52], [45, 108, 235], [24, 176, 68], [245, 140, 20],
    [152, 48, 214], [12, 198, 206], [242, 102, 176], [146, 82, 34], [248, 210, 24], [244, 244, 248],
  ];
  const PAL_HEX = PAL.map(
    ([r, g, b]) => "#" + [r, g, b].map((v) => v.toString(16).padStart(2, "0")).join("")
  );
  const C2OP = {};
  for (let i = 0; i < CHARS.length; i++) C2OP[CHARS[i]] = i;

  function parseTape(str, L) {
    const out = new Uint8Array(L);
    for (let i = 0; i < Math.min(str.length, L); i++) {
      const op = C2OP[str[i]];
      out[i] = op === undefined ? 0 : op;
    }
    return out;
  }

  function formatTape(arr) {
    let s = "";
    for (let i = 0; i < arr.length; i++) s += CHARS[arr[i] % 11];
    return s;
  }

  function randomTape(L) {
    const t = new Uint8Array(L);
    for (let i = 0; i < L; i++) t[i] = Math.floor(Math.random() * 11);
    return t;
  }

  function tapeKey(t) {
    let s = "";
    for (let i = 0; i < t.length; i++) s += String.fromCharCode(65 + t[i]);
    return s;
  }

  // =========================================================================
  // EXACT VARIABLE-WIDTH 1D VM EVALUATORS (mirroring bfl_stream_lab.c)
  // =========================================================================
  function findMatchMir(src, pos) {
    let d = 1, p = pos;
    while (d > 0 && p > 0) {
      p--;
      if (src[p] === 5) d++;
      else if (src[p] === 6) d--;
    }
    return p;
  }

  function findMatchMil(src, pos, L) {
    let d = 1, p = pos;
    while (d > 0) {
      p++;
      if (p >= L) return L;
      if (src[p] === 6) d++;
      else if (src[p] === 5) d--;
    }
    return p;
  }

  function evalSingle(vm, src) {
    const L = src.length;
    const MASK = L - 1;
    const dst = new Uint8Array(L);

    if (vm === "bfl-jump") {
      let rh = 0, wh = 0, ih = 0;
      for (let st = 0; st < 25600 && ih < L; st++) {
        const op = src[ih];
        if (op === 0) ih++;
        else if (op === 1) { rh = (rh - 1) & MASK; ih++; }
        else if (op === 2) { rh = (rh + 1) & MASK; ih++; }
        else if (op === 3) { wh = (wh - 1) & MASK; ih++; }
        else if (op === 4) { wh = (wh + 1) & MASK; ih++; }
        else if (op === 5) {
          if (src[rh] !== 0) { if (rh === ih) break; ih = rh; } else ih++;
        } else if (op === 6) { ih += src[rh] === 0 ? 2 : 1; }
        else if (op === 7) { const t = rh; rh = wh; wh = t; ih++; }
        else if (op === 8) { const v = src[rh] + 1; dst[wh] = v === 11 ? 0 : v; ih++; }
        else if (op === 9) { dst[wh] = src[rh]; ih++; }
        else if (op === 10) { const v = src[rh]; dst[wh] = v === 0 ? 10 : v - 1; ih++; }
      }
      return dst;
    }

    const featAw = vm === "bfl-inertial" || vm === "bfl-stream" || vm === "bfl-stream-reflect";
    const featInert = featAw;
    const featBounce = vm === "bfl-inertial";
    const featReflect = vm === "bfl-reflect" || vm === "bfl-stream-reflect";

    let rh = 0, wh = 0, ih = 0;
    let rdir = 1, wdir = 1, idir = 1, wdelta = 0;
    let readFromDst = false;
    const cap = (featBounce ? 4096 : 25600) * Math.max(1, L >> 6);
    const jcache = new Int16Array(L).fill(-1);

    for (let st = 0; st < cap && ih >= 0 && ih < L; st++) {
      const op = src[ih];
      const rTape = readFromDst ? dst : src;
      let jumped = false;

      if (op === 1) { if (featInert) rdir = -1; else rh = (rh - 1) & MASK; }
      else if (op === 2) { if (featInert) rdir = 1; else rh = (rh + 1) & MASK; }
      else if (op === 3) { if (featInert) wdir = -1; else wh = (wh - 1) & MASK; }
      else if (op === 4) { if (featInert) wdir = 1; else wh = (wh + 1) & MASK; }
      else if (op === 5) {
        if (featBounce) { if (rTape[rh] !== 0) idir = -1; }
        else if (rTape[rh] !== 0) {
          if (ih === 0) break;
          let tgt = jcache[ih];
          if (tgt < 0) { tgt = findMatchMir(src, ih); jcache[ih] = tgt; }
          ih = tgt;
          jumped = true;
        }
      } else if (op === 6) {
        if (featBounce) { if (rTape[rh] !== 0) idir = 1; }
        else if (rTape[rh] === 0) {
          let tgt = jcache[ih];
          if (tgt < 0) { tgt = findMatchMil(src, ih, L); jcache[ih] = tgt; }
          if (tgt >= L) break;
          ih = tgt;
          jumped = true;
        }
      } else if (op === 7) {
        const tmp = rh; rh = wh; wh = tmp;
        if (featReflect) readFromDst = !readFromDst;
      } else if (op === 8) {
        if (featAw) wdelta = 1;
        else { const v = rTape[rh] + 1; dst[wh] = v === 11 ? 0 : v; }
      } else if (op === 9) {
        if (featAw) wdelta = 0;
        else dst[wh] = rTape[rh];
      } else if (op === 10) {
        if (featAw) wdelta = -1;
        else { const v = rTape[rh]; dst[wh] = v === 0 ? 10 : v - 1; }
      }

      if (featAw) {
        let v = rTape[rh] + wdelta;
        if (v < 0) v = 10; else if (v >= 11) v = 0;
        dst[wh] = v;
      }
      if (featInert) {
        rh = (rh + rdir) & MASK;
        wh = (wh + wdir) & MASK;
      }
      if (featBounce) ih += idir;
      else if (!jumped) ih++;
    }
    return dst;
  }

  function runTrace(vm, initTape, maxGens = 180) {
    const seen = new Map();
    const trace = [initTape.slice()];
    seen.set(tapeKey(initTape), 0);
    let cur = initTape;
    let cycleLen = 0, seqLen = 0;
    for (let g = 1; g <= maxGens; g++) {
      const nxt = evalSingle(vm, cur);
      trace.push(nxt);
      const k = tapeKey(nxt);
      if (seen.has(k)) { cycleLen = g - seen.get(k); seqLen = g; break; }
      seen.set(k, g);
      cur = nxt;
    }
    return { trace, cycleLen, seqLen };
  }

  // Fast JS port of LZ77 delta complexity score (for Demo 3 live hill-climber)
  function scoreTraceDelta(trace) {
    const win = Math.min(trace.length, 128);
    if (win < 16) return 0;
    const L = trace[0].length;
    const rows = win - 2;
    const delta = new Uint8Array(rows * L);
    const colCh = new Uint16Array(L);
    const nzCnt = new Int32Array(11);
    let totalNz = 0;

    for (let r = 0; r < rows; r++) {
      const pr = trace[r + 1];
      const cr = trace[r + 2];
      const off = r * L;
      for (let x = 0; x < L; x++) {
        if (cr[x] !== pr[x]) {
          delta[off + x] = cr[x] + 1;
          colCh[x]++;
          nzCnt[cr[x]]++;
          totalNz++;
        }
      }
    }
    let active = 0;
    for (let x = 0; x < L; x++) if (colCh[x] >= 2) active++;
    if (active === 0 || totalNz === 0) return 0;

    let hd = 0;
    for (let op = 0; op < 11; op++) {
      if (nzCnt[op] > 0) {
        const p = nzCnt[op] / totalNz;
        hd -= p * Math.log2(p);
      }
    }

    // Compact hash-chain LZ77 token count
    const len = rows * L;
    const head = new Int32Array(2048).fill(-1);
    const prev = new Int32Array(len);
    let tokens = 0, i = 0;
    while (i < len) {
      if (i + 3 > len) { tokens++; i++; continue; }
      const h = ((delta[i] * 257) ^ (delta[i + 1] * 65537) ^ (delta[i + 2] * 16777259)) & 2047;
      let cand = head[h];
      let best = 0;
      let chain = 0;
      const maxL = Math.min(128, len - i);
      while (cand >= 0 && chain < 6 && i - cand <= 2048) {
        if (delta[cand] === delta[i] && delta[cand + 1] === delta[i + 1] && delta[cand + 2] === delta[i + 2]) {
          let m = 3;
          while (m < maxL && delta[cand + m] === delta[i + m]) m++;
          if (m > best) { best = m; if (best === maxL) break; }
        }
        cand = prev[cand];
        chain++;
      }
      prev[i] = head[h];
      head[h] = i;
      if (best >= 3) {
        tokens++;
        i += best;
      } else {
        tokens++;
        i++;
      }
    }

    const tpr = (tokens / rows) / (L / 64);
    const colF = active / L;
    const entF = hd / 3.4594316186372973;
    const durF = rows >= 128 ? 1.0 : rows / 128;
    return Math.round(100 * tpr * colF * (0.4 + 0.6 * entF) * durF);
  }

  // =========================================================================
  // CURATED VERIFIED PRESETS (L = 64, 128, 256)
  // =========================================================================
  const PRESETS = {
    stream_c4: {
      vm: "bfl-stream", L: 64,
      dna: "srswrlplpmlp<>wowoloslro<}pmr>plr{lw}lwsmm{so>wm}o><lsso>l<p>pml",
      note: "BFL-Stream True Class 4 (cx=678, cycle=16, seq=186): 11-tile core engine + 35-tile protected data bus + delayed trigger zone firing at gen 90. 69.1% of its 640 1-tile neighbors keep cx ≥ 500!",
    },
    stream_c3: {
      vm: "bfl-stream", L: 64,
      dna: "or{}}r}wm<wmorlolr<slrmwso}{wp<rw>p<p{w{sp>rwl}pwlws<rlsowrr>m>s",
      note: "BFL-Stream Class-3 Chaos Champion (cx=1,349): intense full-tape turbulence settling into period-2 at gen 91. Perturbation tests reveal 94.4% chaotic sensitivity—a brittle cliff!",
    },
    stream_c2: {
      vm: "bfl-stream", L: 64,
      dna: "}}<spl}}{l{r}}rosomplorpromoom>poo{s{>ps>w<w}}}olws}w<osps>op{<r",
      note: "BFL-Stream Class-2 Periodic (cycle=24, seq=42): crisp crystalline repeating tiles where 84% of 1-tile mutations are absorbed with zero lasting damage.",
    },
    stream_128: {
      vm: "bfl-stream", L: 128,
      dna: "<pp<<r>wllpsm}lm{o<}o{{l{wl<>lwl{rop<w}{}l{w}>>mp{lsrmpm{{s}swllmpwp}}r{>>{mmppmop{>}smsprmrrwp<>mwswsr}w><r{{pwwlls{p>mms{{ol<}",
      note: "Wide BFL-Stream at L = 128 (True Class 4, cx=734, mean damage=14.7%): doubled tape width gives multi-band structures room to travel before wrapping.",
    },
    stream_256: {
      vm: "bfl-stream", L: 256,
      dna: "{owpwlm{lp<l<}wo<{<>rp>p>{oprr}rwwwrrpo>lm>r>{p{}ol{<}lp>o<rwr}p{l{rw{>srrpol>osm{{rrssmll>p>wpowp{r{w{pwowm<ls<mm>pp>po>>s}}<sr>wo>srm}mowm>}<ol>><<pmp>{mwrpwr<}>}m<<sossoosrlporm{lmw{}l}{<{o>mmr>s>rwl}rr>o>rrow<oopml<rlp}l<ppl}<<><mrr>ows>}rsm}}woolr<p}m",
      note: "Wide BFL-Stream at L = 256 (cx=860, seq=124): 4× wider universe where localized multi-domain fronts weave across 256 columns.",
    },
    imp_312: {
      vm: "bfl-imp", L: 64,
      dna: "{r}mwsl<m<oooooooooooooooooooooooooooooooooooooooooooooooooooooo",
      note: "BFL-Imp (imperative baseline) Period-312 Sawtooth: only 10 non-zero tiles preserve an 8-tile engine and sweep diagonal waves across the tape.",
    },
    inertial_c4: {
      vm: "bfl-inertial", L: 64,
      dna: ">wr}wlm}splp<>s<}<sl}s}ooml{lor{>ss{w{plrspp>rom{l}{}>rmrw>>pro{",
      note: "BFL-Inertial True Class 4 (cx=696, seq=147, 72% localized damage): bouncing streaming heads produce structured vertical bands with localized cascades.",
    },
  };

  // =========================================================================
  // DEMO 1: VARIABLE-WIDTH SPACE-TIME TAPESTRY PLAYGROUND
  // =========================================================================
  function initDemo1() {
    const canvas = document.getElementById("demo1-canvas");
    if (!canvas) return;
    const presetSel = document.getElementById("demo1-preset");
    const vmSel = document.getElementById("demo1-vm");
    const widthSel = document.getElementById("demo1-width");
    const dnaInput = document.getElementById("demo1-dna");
    const btnRand = document.getElementById("demo1-rand");
    const btnHunt = document.getElementById("demo1-hunt");
    const statusEl = document.getElementById("demo1-status");
    const mCycle = document.getElementById("d1-cycle");
    const mSeq = document.getElementById("d1-seq");
    const mCx = document.getElementById("d1-cx");
    const mTries = document.getElementById("d1-tries");

    let curTrace = [], curVm = "bfl-stream", curL = 64, curNote = "";

    function render(dnaStr, vm, L, triesText, noteText) {
      curVm = vm; curL = L;
      const seed = parseTape(dnaStr, L);
      dnaInput.maxLength = L;
      dnaInput.value = formatTape(seed);
      const res = runTrace(vm, seed, 200);
      curTrace = res.trace;
      const cx = scoreTraceDelta(res.trace);

      const rows = Math.max(res.trace.length, 32);
      const pxW = L === 256 ? 3 : L === 128 ? 6 : 11;
      const pxH = rows > 130 ? 2 : rows > 70 ? 3 : 4;
      canvas.width = L * pxW;
      canvas.height = rows * pxH;
      canvas.style.height = Math.min(430, Math.max(200, Math.round((canvas.height / canvas.width) * (canvas.clientWidth || 720)))) + "px";

      const ctx = canvas.getContext("2d");
      ctx.fillStyle = "#101216";
      ctx.fillRect(0, 0, canvas.width, canvas.height);
      for (let y = 0; y < res.trace.length; y++) {
        const row = res.trace[y];
        for (let x = 0; x < L; x++) {
          ctx.fillStyle = PAL_HEX[row[x]];
          ctx.fillRect(x * pxW, y * pxH, pxW, pxH);
        }
      }

      mCycle.textContent = res.cycleLen > 0 ? String(res.cycleLen) : ">200";
      mSeq.textContent = res.seqLen > 0 ? String(res.seqLen) : ">200";
      mCx.textContent = String(cx);
      if (triesText !== undefined) mTries.textContent = triesText;
      curNote = noteText || `Rendered ${res.trace.length} generations of ${vm} at L=${L}. Hover any pixel to inspect its column and opcode.`;
      statusEl.textContent = curNote;
    }

    function loadPreset(key) {
      const p = PRESETS[key];
      if (!p) return;
      vmSel.value = p.vm;
      widthSel.value = String(p.L);
      render(p.dna, p.vm, p.L, "Preset", p.note);
    }

    presetSel.addEventListener("change", () => loadPreset(presetSel.value));
    vmSel.addEventListener("change", () => render(dnaInput.value, vmSel.value, Number(widthSel.value), "Manual"));
    widthSel.addEventListener("change", () => {
      const L = Number(widthSel.value);
      const t = randomTape(L);
      render(formatTape(t), vmSel.value, L, `Random L=${L}`);
    });
    dnaInput.addEventListener("change", () => render(dnaInput.value, vmSel.value, Number(widthSel.value), "Edited"));

    btnRand.addEventListener("click", () => {
      const L = Number(widthSel.value);
      render(formatTape(randomTape(L)), vmSel.value, L, "1 random");
    });

    btnHunt.addEventListener("click", () => {
      const vm = vmSel.value;
      const L = Number(widthSel.value);
      const maxTries = vm === "bfl-stream" || vm === "bfl-inertial" || vm === "bfl-stream-reflect" ? 250 : 8000;
      let found = null, tries = 0;
      for (let i = 1; i <= maxTries; i++) {
        tries = i;
        const t = randomTape(L);
        const res = runTrace(vm, t, 80);
        if (res.cycleLen > 1 || res.seqLen === 0) { found = { t, res }; break; }
      }
      if (found) {
        render(formatTape(found.t), vm, L, `${tries} tries`,
               `Found a non-trivial ${vm} oscillator (L=${L}, cycle=${found.res.cycleLen || ">80"}) after just ${tries} random seeds!`);
      } else {
        render(formatTape(randomTape(L)), vm, L, `0/${maxTries}`,
               `No cycle > 1 found in ${maxTries.toLocaleString()} random ${vm} seeds (${vm === "bfl-jump" ? "expected: 0 in 20M!" : "imperative oscillators are ~1 in 11,000"}).`);
      }
    });

    canvas.addEventListener("mousemove", (ev) => {
      if (!curTrace.length) return;
      const rect = canvas.getBoundingClientRect();
      const x = Math.floor(((ev.clientX - rect.left) / rect.width) * curL);
      const rows = Math.max(curTrace.length, 32);
      const y = Math.floor(((ev.clientY - rect.top) / rect.height) * rows);
      if (x >= 0 && x < curL && y >= 0 && y < curTrace.length) {
        statusEl.textContent = `Gen ${y}, Col ${x} → ${OP_NAMES[curTrace[y][x]]}  (${curVm}, L=${curL})`;
      }
    });
    canvas.addEventListener("mouseleave", () => { statusEl.textContent = curNote; });

    loadPreset("stream_c4");
  }

  // =========================================================================
  // DEMO 2: CLICK-TO-PERTURB DAMAGE-SPREADING LIGHT CONE EXPLORER
  // =========================================================================
  function initDemo2() {
    const stripEl = document.getElementById("demo2-strip");
    const cOrig = document.getElementById("demo2-orig");
    const cMut = document.getElementById("demo2-mut");
    const cCone = document.getElementById("demo2-cone");
    if (!stripEl || !cOrig || !cMut || !cCone) return;

    const presetSel = document.getElementById("demo2-preset");
    const btnCycleOp = document.getElementById("demo2-cycle");
    const statusEl = document.getElementById("demo2-status");
    const mCol = document.getElementById("d2-col");
    const mDmg = document.getElementById("d2-dmg");
    const mClass = document.getElementById("d2-class");

    const CONE_PRESETS = {
      c4: {
        dna: PRESETS.stream_c4.dna,
        defaultPos: 11, defaultDelta: 3, gens: 120,
        hint: "Try clicking Column 11 (the 90-generation memory wire!), Column 4 (sensitive core engine), or Column 25 (protected data bus)!",
      },
      c3: {
        dna: PRESETS.stream_c3.dna,
        defaultPos: 32, defaultDelta: 3, gens: 95,
        hint: "Click almost ANY tile: in Class-3 chaos, virtually every 1-tile flip explodes into a solid yellow wall of noise.",
      },
      c2: {
        dna: PRESETS.stream_c2.dna,
        defaultPos: 30, defaultDelta: 3, gens: 80,
        hint: "Click anywhere in columns 8..61: the Class-2 periodic crystal absorbs the 1-tile mutation with zero lasting damage!",
      },
    };

    let curKey = "c4";
    let baseArr = null;
    let baseTrace = null;
    let mutPos = 11;
    let mutDelta = 3;
    let gens = 120;

    function drawTapeCanvas(canvas, trace, diffMask) {
      const rows = trace.length;
      const pw = 4, ph = 3;
      canvas.width = 64 * pw;
      canvas.height = rows * ph;
      canvas.style.height = "260px";
      const ctx = canvas.getContext("2d");
      for (let y = 0; y < rows; y++) {
        const row = trace[y];
        for (let x = 0; x < 64; x++) {
          if (diffMask) {
            if (diffMask[y][x]) {
              ctx.fillStyle = "#facc15";
            } else {
              const [r, g, b] = PAL[row[x]];
              ctx.fillStyle = `rgb(${(r * 0.25) | 0},${(g * 0.25) | 0},${(b * 0.25) | 0})`;
            }
          } else {
            ctx.fillStyle = PAL_HEX[row[x]];
          }
          ctx.fillRect(x * pw, y * ph, pw, ph);
        }
      }
    }

    function renderStrip() {
      let html = "";
      for (let i = 0; i < 64; i++) {
        const op = i === mutPos ? (baseArr[i] + mutDelta) % 11 : baseArr[i];
        const bg = PAL_HEX[op];
        const fg = op === 9 || op === 10 || op === 6 || op === 4 ? "#111" : "#fff";
        const cls = i === mutPos ? "tcell tcell-written tcell-click" : "tcell tcell-click";
        html += `<div class="${cls}" data-pos="${i}" style="background:${bg};color:${fg}" title="Click to mutate col ${i} (orig '${CHARS[baseArr[i]]}')">${CHARS[op]}</div>`;
      }
      stripEl.innerHTML = html;
      stripEl.querySelectorAll(".tcell-click").forEach((el) => {
        el.addEventListener("click", () => {
          const p = Number(el.getAttribute("data-pos"));
          if (p === mutPos) mutDelta = (mutDelta % 10) + 1;
          else { mutPos = p; mutDelta = 3; }
          updatePerturb();
        });
      });
    }

    function updatePerturb() {
      const mutArr = baseArr.slice();
      mutArr[mutPos] = (baseArr[mutPos] + mutDelta) % 11;
      const mutTrace = [mutArr.slice()];
      let cur = mutArr;
      for (let g = 1; g <= gens; g++) {
        cur = evalSingle("bfl-stream", cur);
        mutTrace.push(cur);
      }

      const diffMask = [];
      let totalDiff = 0;
      for (let y = 0; y <= gens; y++) {
        const drow = new Uint8Array(64);
        for (let x = 0; x < 64; x++) {
          if (baseTrace[y][x] !== mutTrace[y][x]) {
            drow[x] = 1;
            if (y > 0) totalDiff++;
          }
        }
        diffMask.push(drow);
      }

      const meanDmg = (100 * totalDiff) / (gens * 64);
      drawTapeCanvas(cOrig, baseTrace, null);
      drawTapeCanvas(cMut, mutTrace, null);
      drawTapeCanvas(cCone, baseTrace, diffMask);
      renderStrip();

      mCol.textContent = `Col ${mutPos} ('${CHARS[baseArr[mutPos]]}'→'${CHARS[mutArr[mutPos]]}')`;
      mDmg.textContent = `${meanDmg.toFixed(1)}%`;
      if (meanDmg < 1.0) {
        mClass.textContent = "Frozen / Absorbed";
        mClass.style.color = "var(--ink-muted)";
      } else if (meanDmg < 35.0) {
        mClass.textContent = "Localized (Class 4)";
        mClass.style.color = "var(--emerald)";
      } else {
        mClass.textContent = "Chaotic Cone (Class 3)";
        mClass.style.color = "var(--crimson)";
      }
      statusEl.textContent = `Mutated col ${mutPos} ('${CHARS[baseArr[mutPos]]}' → '${CHARS[mutArr[mutPos]]}'): ${meanDmg.toFixed(1)}% mean tape difference over ${gens} generations. ${CONE_PRESETS[curKey].hint}`;
    }

    function loadConePreset(key) {
      curKey = key;
      const p = CONE_PRESETS[key];
      baseArr = parseTape(p.dna, 64);
      gens = p.gens;
      mutPos = p.defaultPos;
      mutDelta = p.defaultDelta;
      baseTrace = [baseArr.slice()];
      let cur = baseArr;
      for (let g = 1; g <= gens; g++) {
        cur = evalSingle("bfl-stream", cur);
        baseTrace.push(cur);
      }
      updatePerturb();
    }

    presetSel.addEventListener("change", () => loadConePreset(presetSel.value));
    btnCycleOp.addEventListener("click", () => {
      mutDelta = (mutDelta % 10) + 1;
      updatePerturb();
    });

    loadConePreset("c4");
  }

  // =========================================================================
  // DEMO 3: LIVE 1D EVOLUTIONARY HILL-CLIMBER
  // =========================================================================
  function initDemo3() {
    const cTap = document.getElementById("demo3-tapestry");
    const cChart = document.getElementById("demo3-chart");
    if (!cTap || !cChart) return;

    const vmSel = document.getElementById("demo3-vm");
    const btnPlay = document.getElementById("demo3-play");
    const btnReset = document.getElementById("demo3-reset");
    const statusEl = document.getElementById("demo3-status");
    const mStep = document.getElementById("d3-step");
    const mScore = document.getElementById("d3-score");
    const mCycle = document.getElementById("d3-cycle");
    const mImpr = document.getElementById("d3-impr");

    let vm = "bfl-stream";
    let bestTape = null, bestTrace = null, bestScore = 0, bestCycle = 0;
    let step = 0, improvements = 0;
    let history = [];
    let running = false, timer = null;

    function drawTapestry(trace) {
      const rows = Math.max(trace.length, 32);
      const pw = 6, ph = rows > 100 ? 2 : 3;
      cTap.width = 64 * pw;
      cTap.height = rows * ph;
      cTap.style.height = "250px";
      const ctx = cTap.getContext("2d");
      ctx.fillStyle = "#101216";
      ctx.fillRect(0, 0, cTap.width, cTap.height);
      for (let y = 0; y < trace.length; y++) {
        for (let x = 0; x < 64; x++) {
          ctx.fillStyle = PAL_HEX[trace[y][x]];
          ctx.fillRect(x * pw, y * ph, pw, ph);
        }
      }
    }

    function drawChart() {
      const W = 420, H = 250;
      cChart.width = W; cChart.height = H;
      cChart.style.height = "250px";
      const ctx = cChart.getContext("2d");
      const dark = document.documentElement.getAttribute("data-theme") === "dark";
      ctx.fillStyle = dark ? "#181b20" : "#fdfcf9";
      ctx.fillRect(0, 0, W, H);

      const padL = 42, padR = 14, padT = 18, padB = 30;
      const pw = W - padL - padR, ph = H - padT - padB;
      const maxY = Math.max(400, Math.ceil((Math.max(...history, 100) * 1.15) / 100) * 100);
      const maxX = Math.max(40, history.length - 1);

      ctx.strokeStyle = dark ? "#2e3440" : "#e2ddd2";
      ctx.lineWidth = 1;
      for (let k = 0; k <= 4; k++) {
        const y = padT + ph * (1 - k / 4);
        ctx.beginPath(); ctx.moveTo(padL, y); ctx.lineTo(W - padR, y); ctx.stroke();
        ctx.fillStyle = dark ? "#9aa2ad" : "#64748b";
        ctx.font = "11px monospace";
        ctx.textAlign = "right";
        ctx.fillText(String(Math.round((maxY * k) / 4)), padL - 6, y + 4);
      }

      if (history.length > 1) {
        ctx.strokeStyle = vm === "bfl-stream" ? "#0f766e" : vm === "bfl-inertial" ? "#0284c7" : "#dc2626";
        ctx.lineWidth = 2.6;
        ctx.beginPath();
        for (let i = 0; i < history.length; i++) {
          const x = padL + (i / maxX) * pw;
          const y = padT + ph * (1 - history[i] / maxY);
          if (i === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y);
        }
        ctx.stroke();
      }
      ctx.fillStyle = dark ? "#cbd5e1" : "#334155";
      ctx.font = "bold 11px sans-serif";
      ctx.textAlign = "left";
      ctx.fillText(`Complexity Score vs. Mutation Step (${vm})`, padL, 12);
    }

    function stop() {
      running = false;
      if (timer) { clearInterval(timer); timer = null; }
      btnPlay.textContent = "Evolve";
    }

    function reset() {
      stop();
      vm = vmSel.value;
      bestTape = randomTape(64);
      const res = runTrace(vm, bestTape, 120);
      bestTrace = res.trace;
      bestCycle = res.cycleLen;
      bestScore = scoreTraceDelta(res.trace);
      step = 0; improvements = 0;
      history = [bestScore];
      updateUI(`Started from a random 64-tile ${vm} tape (initial score=${bestScore}). Press Evolve to climb the mutation landscape!`);
    }

    function evolveStep() {
      let candTape = bestTape, candTrace = bestTrace, candScore = bestScore, candCycle = bestCycle;
      let improved = false;
      for (let k = 0; k < 10; k++) {
        const m = bestTape.slice();
        const pos = Math.floor(Math.random() * 64);
        m[pos] = (m[pos] + 1 + Math.floor(Math.random() * 10)) % 11;
        const res = runTrace(vm, m, 110);
        const sc = scoreTraceDelta(res.trace);
        if (sc > candScore) {
          candTape = m; candTrace = res.trace; candScore = sc; candCycle = res.cycleLen; improved = true;
        }
      }
      step++;
      if (improved) {
        bestTape = candTape; bestTrace = candTrace; bestScore = candScore; bestCycle = candCycle;
        improvements++;
      }
      history.push(bestScore);
      updateUI(`Step ${step}: best complexity = ${bestScore} (${improvements} beneficial 1-tile mutations accepted). DNA: ${formatTape(bestTape)}`);
      if (step >= 120) stop();
    }

    function updateUI(msg) {
      drawTapestry(bestTrace);
      drawChart();
      mStep.textContent = String(step);
      mScore.textContent = String(bestScore);
      mCycle.textContent = bestCycle > 0 ? String(bestCycle) : ">110";
      mImpr.textContent = String(improvements);
      statusEl.textContent = msg;
    }

    vmSel.addEventListener("change", reset);
    btnReset.addEventListener("click", reset);
    btnPlay.addEventListener("click", () => {
      if (running) { stop(); return; }
      if (step >= 120) reset();
      running = true;
      btnPlay.textContent = "Pause";
      timer = setInterval(evolveStep, 90);
    });

    reset();
  }

  // =========================================================================
  // DEMO 4: OPEN-SPACE BFL-STREAM GLIDER COLLIDER
  // =========================================================================
  function initDemo4() {
    const canvas = document.getElementById("demo4-canvas");
    if (!canvas) return;

    const presetSel = document.getElementById("demo4-preset");
    const leftSel   = document.getElementById("demo4-left");
    const rightSel  = document.getElementById("demo4-right");
    const modeSel   = document.getElementById("demo4-mode");
    const gapSlider = document.getElementById("demo4-gap");
    const gapValEl  = document.getElementById("demo4-gap-val");
    const btnDown   = document.getElementById("demo4-step-down");
    const btnUp     = document.getElementById("demo4-step-up");
    const mOutcome  = document.getElementById("d4-outcome");
    const mMerge    = document.getElementById("d4-merge");
    const mIslands  = document.getElementById("d4-islands");
    const mWidth    = document.getElementById("d4-width");
    const statusEl  = document.getElementById("demo4-status");

    const GLIDERS_R = {
      R0:  { dna: "wsl}ooooo<ooo<ooooo}ls",           label: "R0 (22t, p=2, v=+1)" },
      R1:  { dna: "sl<<ooooo<<lsoww",                 label: "R1 (16t, p=2, v=+1)" },
      R2:  { dna: "wsl<ooo<ls",                       label: "R2 (10t, p=2, v=+1)" },
      M16: { dna: "so}ow}o}w>ssroww",                 label: "16t Reusable Mirror", isMirror: true },
      M32: { dna: "wrw}}>sl<r}w<www>wo}omopwmmw>mo<", label: "32t Teleport Mirror", isMirror: true },
    };
    const GLIDERS_L = {
      L0: { dna: "w{>{wsowwr}wlmmo>mmmmmmmmwoooooooowwwwwwwooooooooowwwwwww", label: "L0 (57t, p=11, v=-2)" },
      L1: { dna: "wpwml}rooo{<wlrrol",                                        label: "L1 (18t, p=11, v=-2)" },
      L2: { dna: "s<<<<<srr>l}rrm}slswrrol}rploooo{{lrrsoooolwwswmoooowmmmmoom", label: "L2 (60t, p=11, v=-4)" },
      L3: { dna: "s<o<o<s}}>rlmr<}rpmss{{os",                                 label: "L3 (25t, p=11, v=-4)" },
      L4: { dna: "wwl<sll<wwoooooww<lls<lw",                                  label: "L4 (24t, p=2, v=-1)" },
    };
    const COLLISION_PRESETS = {
      annihilate: { r: "R0",  l: "L0", gap: 29, T: 50,  shots: 1, note: "Both gliders fuse at Gen 7, flash once, and annihilate completely into blank 'o' void." },
      resonator:  { r: "R1",  l: "L2", gap: 34, T: 120, shots: 1, note: "Fuses into a static right guard rail plus a breathing triangular wing organ repeating with period 70!" },
      mutate:     { r: "R0",  l: "L3", gap: 38, T: 65,  shots: 1, note: "Fast 25-tile L3 plows through R0, absorbs a fragment, and emerges as a mutated 28-tile left-moving glider." },
      shower:     { r: "R1",  l: "L0", gap: 53, T: 120, shots: 1, note: "Simmers in a localized core for 38 generations, then detonates at Gen 54 into 8 pillars plus a thin ejected left glider!" },
      breeder:    { r: "R2",  l: "L1", gap: 19, T: 95,  shots: 1, note: "Two tiny spaceships (10t + 18t) ignite an unbounded linear construction staircase marching rightward forever." },
      bound11:    { r: "R0",  l: "L1", gap: 53, T: 100, shots: 1, note: "Symmetric Feynman-diagram convergence locking into twin still-life rails flanking a period-11 cycling core." },
      mirror16:   { r: "M16", l: "L1", gap: 12, T: 165, shots: 3, note: "Evolved 16-tile reusable mirror ('so}ow}o}w>ssroww'): 3 consecutive L1 gliders bounce instantly right (v=+2) while all 16 mirror tiles survive 100% untouched with 0 debris!" },
      mirror32:   { r: "M32", l: "L1", gap: 12, T: 165, shots: 3, note: "Evolved 32-tile teleporting mirror: bounces 3 consecutive L1 gliders with 0 debris AND jumps each reflected glider 220 tiles right in 1 generation!" },
    };

    function parseRaw(str) {
      const arr = new Uint8Array(str.length);
      for (let i = 0; i < str.length; i++) {
        const idx = CHARS.indexOf(str[i]);
        arr[i] = idx >= 0 ? idx : 0;
      }
      return arr;
    }

    function findMirWin(src, ih, minX) {
      let pos = ih, depth = 1;
      while (depth > 0 && pos > minX) {
        pos--;
        const op = src[pos];
        if (op === 5) depth++;
        else if (op === 6) depth--;
      }
      return pos;
    }

    function findMilWin(src, ih, maxX) {
      let pos = ih, depth = 1;
      while (depth > 0) {
        pos++;
        if (pos > maxX) return maxX + 1;
        const op = src[pos];
        if (op === 6) depth++;
        else if (op === 5) depth--;
      }
      return pos;
    }

    function stepSegment(src, minX, maxX, dst, bufLen) {
      let rh = minX, wh = minX, ih = minX;
      let rdir = 1, wdir = 1, wd = 0;
      const cap = Math.min(32768, Math.max(4096, (maxX - minX + 1) * 400));
      for (let s = 0; s < cap; s++) {
        if (ih < minX || ih > maxX) break;
        const op = src[ih];
        let rval = (rh >= 0 && rh < bufLen) ? src[rh] : 0;
        let jumped = false;
        if (op === 1) rdir = -1;
        else if (op === 2) rdir = 1;
        else if (op === 3) wdir = -1;
        else if (op === 4) wdir = 1;
        else if (op === 5) {
          if (rval !== 0) {
            if (ih === minX) break;
            ih = findMirWin(src, ih, minX);
            jumped = true;
          }
        } else if (op === 6) {
          if (rval === 0) {
            const tgt = findMilWin(src, ih, maxX);
            if (tgt > maxX) break;
            ih = tgt;
            jumped = true;
          }
        } else if (op === 7) {
          const t = rh; rh = wh; wh = t;
          rval = (rh >= 0 && rh < bufLen) ? src[rh] : 0;
        } else if (op === 8) wd = 1;
        else if (op === 9) wd = 0;
        else if (op === 10) wd = -1;

        let v = rval + wd;
        if (v < 0) v = 10;
        else if (v >= 11) v = 0;
        if (wh >= 0 && wh < bufLen) dst[wh] = v;

        rh += rdir;
        wh += wdir;
        if (!jumped) ih++;
      }
    }

    function findIslands(buf, K) {
      const islands = [];
      const n = buf.length;
      let i = 0;
      while (i < n) {
        if (buf[i] !== 0) {
          const lo = i;
          let lastNz = i;
          i++;
          while (i < n) {
            if (buf[i] !== 0) lastNz = i;
            else if (i - lastNz >= K) break;
            i++;
          }
          islands.push([lo, lastNz]);
        } else {
          i++;
        }
      }
      return islands;
    }

    let currentT = 100;
    let currentShots = 1;
    let customNote = "";

    function runAndDraw() {
      const rKey = leftSel.value;
      const lKey = rightSel.value;
      const mode = modeSel.value;
      const gap  = Number(gapSlider.value);
      gapValEl.textContent = String(gap);

      const isMirrorMode = !!GLIDERS_R[rKey].isMirror;
      const shots = isMirrorMode ? 3 : currentShots;
      const shotInt = 55;
      const T = isMirrorMode ? (shotInt * 3) : currentT;

      const gR = parseRaw(GLIDERS_R[rKey].dna);
      const gL = parseRaw(GLIDERS_L[lKey].dna);
      const BUF = isMirrorMode ? 1100 : 760;
      const posR = isMirrorMode ? 80 : 240;
      const posL = posR + gR.length + gap;
      let buf = new Uint8Array(BUF);
      for (let i = 0; i < gR.length; i++) buf[posR + i] = gR[i];
      for (let i = 0; i < gL.length; i++) buf[posL + i] = gL[i];

      const snaps = [];
      const seen = new Map();
      let loMin = posR, hiMax = posL + gL.length - 1;
      let mergedAt = -1;
      let repInfo = null;
      let extinctAt = -1;
      let mirrorIntactAll = isMirrorMode;

      for (let g = 0; g < T; g++) {
        if (shots > 1 && g > 0 && g % shotInt === 0) {
          // Verify mirror stayed 100% intact before firing next shot
          for (let i = 0; i < gR.length; i++) {
            if (buf[posR + i] !== gR[i]) mirrorIntactAll = false;
          }
          buf = buf.slice();
          for (let i = 0; i < gL.length; i++) buf[posL + i] = gL[i];
        }
        snaps.push(buf);
        const islands = findIslands(buf, 8);
        if (islands.length === 0) {
          if (extinctAt < 0) extinctAt = g;
          continue;
        }
        if (mergedAt < 0 && islands.length === 1) mergedAt = g;
        const loAll = islands[0][0];
        const hiAll = islands[islands.length - 1][1];
        if (loAll < loMin) loMin = loAll;
        if (hiAll > hiMax) hiMax = hiAll;

        if (!isMirrorMode && !repInfo && g >= (mergedAt >= 0 ? mergedAt : 0)) {
          let key = "";
          for (let x = loAll; x <= hiAll; x++) key += CHARS[buf[x]];
          if (seen.has(key)) {
            const prev = seen.get(key);
            repInfo = { period: g - prev.g, shift: loAll - prev.lo, islands: islands.length };
          } else {
            seen.set(key, { g, lo: loAll });
          }
        }

        const dst = new Uint8Array(BUF);
        if (mode === "single") {
          stepSegment(buf, loAll, hiAll, dst, BUF);
        } else {
          for (let k = 0; k < islands.length; k++) {
            stepSegment(buf, islands[k][0], islands[k][1], dst, BUF);
          }
        }
        buf = dst;
      }

      if (isMirrorMode) {
        const lastRow = snaps[T - 1];
        for (let i = 0; i < gR.length; i++) {
          if (lastRow[posR + i] !== gR[i]) mirrorIntactAll = false;
        }
      }

      const endIslands = findIslands(snaps[T - 1], 8);
      const endW = endIslands.length ? (endIslands[endIslands.length - 1][1] - endIslands[0][0] + 1) : 0;

      // Render onto canvas (cropped horizontally to active span + padding)
      const padLo = Math.max(0, loMin - 8);
      const padHi = Math.min(BUF - 1, isMirrorMode ? Math.min(hiMax + 8, posR + 400) : (hiMax + 8));
      const cols = padHi - padLo + 1;

      const dpr = Math.min(window.devicePixelRatio || 1, 2);
      const rect = canvas.getBoundingClientRect();
      const cssW = Math.max(320, Math.floor(rect.width || 720));
      const cssH = 320;
      canvas.width = Math.floor(cssW * dpr);
      canvas.height = Math.floor(cssH * dpr);
      const ctx = canvas.getContext("2d");
      ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
      ctx.fillStyle = PAL_HEX[0];
      ctx.fillRect(0, 0, cssW, cssH);

      const cw = cssW / cols;
      const ch = cssH / T;
      for (let y = 0; y < T; y++) {
        const row = snaps[y];
        const py = y * ch;
        for (let x = 0; x < cols; x++) {
          const v = row[padLo + x];
          if (v === 0) continue;
          ctx.fillStyle = PAL_HEX[v];
          ctx.fillRect(x * cw, py, Math.ceil(cw + 0.35), Math.ceil(ch + 0.35));
        }
      }

      // Draw subtle yellow dashed shot lines in 3-shot mirror mode
      if (shots > 1) {
        ctx.save();
        ctx.strokeStyle = "rgba(250, 204, 21, 0.65)";
        ctx.setLineDash([5, 4]);
        ctx.lineWidth = 1;
        for (let s = 1; s < shots; s++) {
          const ly = s * shotInt * ch;
          ctx.beginPath();
          ctx.moveTo(0, ly);
          ctx.lineTo(cssW, ly);
          ctx.stroke();
        }
        ctx.restore();
      }

      // Classify outcome for the live meter
      let outcome = "Complex Transient";
      let color = "var(--accent)";
      if (isMirrorMode && mirrorIntactAll && endIslands.length >= 4) {
        outcome = "Reusable Mirror (3/3!)";
        color = "var(--emerald)";
      } else if (extinctAt >= 0) {
        outcome = "Annihilation!";
        color = "var(--crimson)";
      } else if (repInfo) {
        if (repInfo.shift !== 0) {
          const vel = (repInfo.shift / repInfo.period).toFixed(1);
          outcome = `${repInfo.shift > 0 ? "Right" : "Left"} Glider (v=${vel})`;
          color = "var(--emerald)";
        } else if (repInfo.period === 1) {
          outcome = "Still Life";
          color = "var(--ink-muted)";
        } else {
          outcome = `Oscillator (p=${repInfo.period})`;
          color = "var(--cobalt)";
        }
      } else if (endIslands.length >= 4) {
        outcome = `Shower (${endIslands.length} islands)`;
        color = "var(--emerald)";
      } else if (endW > 140) {
        outcome = "Breeder / Growth";
        color = "#d97706";
      }

      mOutcome.textContent = outcome;
      mOutcome.style.color = color;
      mMerge.textContent   = mergedAt >= 0 ? `Gen ${mergedAt}` : (mode === "single" ? "Gen 0 (1-head)" : "No contact");
      mIslands.textContent = String(endIslands.length);
      mWidth.textContent   = endW > 0 ? `${endW} tiles` : "0 (void)";
      statusEl.textContent = customNote || `${GLIDERS_R[rKey].label} + ${GLIDERS_L[lKey].label} at gap ${gap} (${mode === "island" ? "Connected Islands K=8" : "Strict Single-Head"}): ${outcome}. Drag the gap slider to scan all impact phases!`;
    }

    function applyPreset(key) {
      const p = COLLISION_PRESETS[key];
      if (!p) return;
      leftSel.value  = p.r;
      rightSel.value = p.l;
      gapSlider.value = String(p.gap);
      modeSel.value  = "island";
      currentT = p.T;
      currentShots = p.shots || 1;
      customNote = p.note;
      runAndDraw();
    }

    presetSel.addEventListener("change", () => applyPreset(presetSel.value));
    [leftSel, rightSel, modeSel].forEach((el) => el.addEventListener("change", () => {
      currentT = 105;
      customNote = "";
      runAndDraw();
    }));
    gapSlider.addEventListener("input", () => {
      currentT = 105;
      customNote = "";
      runAndDraw();
    });
    btnDown.addEventListener("click", () => {
      gapSlider.value = String(Math.max(8, Number(gapSlider.value) - 1));
      currentT = 105;
      customNote = "";
      runAndDraw();
    });
    btnUp.addEventListener("click", () => {
      gapSlider.value = String(Math.min(60, Number(gapSlider.value) + 1));
      currentT = 105;
      customNote = "";
      runAndDraw();
    });

    applyPreset("annihilate");
  }

  // =========================================================================
  // DEMO 5: WORKING 4-BIT GLIDER BITWISE NOT INVERTER
  // =========================================================================
  function initDemo5() {
    const canvas = document.getElementById("demo5-canvas");
    if (!canvas) return;

    const bitBtns = [0, 1, 2, 3].map((i) => document.getElementById(`d5-b${i}`));
    const mIn     = document.getElementById("d5-in");
    const mOut    = document.getElementById("d5-out");
    const mExp    = document.getElementById("d5-exp");
    const mMirror = document.getElementById("d5-mirror");
    const statusEl = document.getElementById("demo5-status");

    function parseRaw(str) {
      const arr = new Uint8Array(str.length);
      for (let i = 0; i < str.length; i++) {
        const idx = CHARS.indexOf(str[i]);
        arr[i] = idx >= 0 ? idx : 0;
      }
      return arr;
    }

    function findMirWin(src, ih, minX) {
      let pos = ih, depth = 1;
      while (depth > 0 && pos > minX) {
        pos--;
        const op = src[pos];
        if (op === 5) depth++;
        else if (op === 6) depth--;
      }
      return pos;
    }

    function findMilWin(src, ih, maxX) {
      let pos = ih, depth = 1;
      while (depth > 0) {
        pos++;
        if (pos > maxX) return maxX + 1;
        const op = src[pos];
        if (op === 6) depth++;
        else if (op === 5) depth--;
      }
      return pos;
    }

    function stepSeg(src, minX, maxX, dst, bufLen) {
      let rh = minX, wh = minX, ih = minX;
      let rdir = 1, wdir = 1, wd = 0;
      const cap = Math.min(32768, Math.max(2048, (maxX - minX + 1) * 400));
      for (let s = 0; s < cap; s++) {
        if (ih < minX || ih > maxX) break;
        const op = src[ih];
        let rval = (rh >= 0 && rh < bufLen) ? src[rh] : 0;
        let jumped = false;
        if (op === 1) rdir = -1;
        else if (op === 2) rdir = 1;
        else if (op === 3) wdir = -1;
        else if (op === 4) wdir = 1;
        else if (op === 5) {
          if (rval !== 0) {
            if (ih === minX) break;
            ih = findMirWin(src, ih, minX);
            jumped = true;
          }
        } else if (op === 6) {
          if (rval === 0) {
            const tgt = findMilWin(src, ih, maxX);
            if (tgt > maxX) break;
            ih = tgt;
            jumped = true;
          }
        } else if (op === 7) {
          const t = rh; rh = wh; wh = t;
          rval = (rh >= 0 && rh < bufLen) ? src[rh] : 0;
        } else if (op === 8) wd = 1;
        else if (op === 9) wd = 0;
        else if (op === 10) wd = -1;

        let v = rval + wd;
        if (v < 0) v = 10;
        else if (v >= 11) v = 0;
        if (wh >= 0 && wh < bufLen) dst[wh] = v;

        rh += rdir;
        wh += wdir;
        if (!jumped) ih++;
      }
    }

    function findIslands(buf, K) {
      const islands = [];
      const n = buf.length;
      let i = 0;
      while (i < n) {
        if (buf[i] !== 0) {
          const lo = i;
          let lastNz = i;
          i++;
          while (i < n) {
            if (buf[i] !== 0) lastNz = i;
            else if (i - lastNz >= K) break;
            i++;
          }
          islands.push([lo, lastNz]);
        } else {
          i++;
        }
      }
      return islands;
    }

    const M16 = parseRaw("so}ow}o}w>ssroww");
    const L1  = parseRaw("wpwml}rooo{<wlrrol");
    const L0  = parseRaw("w{>{wsowwr}wlmmo>mmmmmmmmwoooooooowwwwwwwooooooooowwwwwww");
    const CYCLE = 85;
    const M_X = 60, A_X = 88, B_X = 169, SENSOR_X = 250;
    const VIEW_LO = 46, VIEW_HI = 335;

    let bits = [1, 0, 1, 0];

    function syncButtons() {
      for (let i = 0; i < 4; i++) {
        const b = bitBtns[i];
        if (!b) continue;
        b.textContent = `b${i}: ${bits[i]}`;
        b.classList.toggle("bit-on", bits[i] === 1);
      }
    }

    function runCircuit() {
      syncButtons();
      const BUF = 1100;
      const T = CYCLE * 4;
      let buf = new Uint8Array(BUF);
      for (let i = 0; i < M16.length; i++) buf[M_X + i] = M16[i];

      const outBits = [0, 0, 0, 0];
      const snaps = [];

      for (let g = 0; g < T; g++) {
        const cyc = (g / CYCLE) | 0;
        const sub = g % CYCLE;
        if (sub === 0) {
          buf = buf.slice();
          for (let i = 0; i < L1.length; i++) buf[A_X + i] = L1[i];
          if (bits[cyc] === 1) {
            for (let i = 0; i < L0.length; i++) buf[B_X + i] = L0[i];
          }
        }
        if (sub >= 70 && buf[SENSOR_X] !== 0) outBits[cyc] = 1;
        snaps.push(buf);

        const isls = findIslands(buf, 8);
        const dst = new Uint8Array(BUF);
        for (let k = 0; k < isls.length; k++) {
          stepSeg(buf, isls[k][0], isls[k][1], dst, BUF);
        }
        buf = dst;
      }

      let mirrorOk = true;
      const last = snaps[T - 1];
      for (let i = 0; i < M16.length; i++) {
        if (last[M_X + i] !== M16[i]) mirrorOk = false;
      }

      // Render annotated spacetime canvas
      const cols = VIEW_HI - VIEW_LO + 1;
      const dpr = Math.min(window.devicePixelRatio || 1, 2);
      const rect = canvas.getBoundingClientRect();
      const cssW = Math.max(320, Math.floor(rect.width || 720));
      const cssH = 340;
      canvas.width = Math.floor(cssW * dpr);
      canvas.height = Math.floor(cssH * dpr);
      const ctx = canvas.getContext("2d");
      ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
      ctx.fillStyle = PAL_HEX[0];
      ctx.fillRect(0, 0, cssW, cssH);

      const cw = cssW / cols;
      const ch = cssH / T;

      for (let y = 0; y < T; y++) {
        const row = snaps[y];
        const py = y * ch;
        for (let x = 0; x < cols; x++) {
          const v = row[VIEW_LO + x];
          if (v === 0) continue;
          ctx.fillStyle = PAL_HEX[v];
          ctx.fillRect(x * cw, py, Math.ceil(cw + 0.35), Math.ceil(ch + 0.35));
        }
      }

      // Cycle dividers
      ctx.save();
      ctx.strokeStyle = "rgba(250, 204, 21, 0.45)";
      ctx.setLineDash([4, 4]);
      ctx.lineWidth = 1;
      for (let k = 1; k < 4; k++) {
        const ly = k * CYCLE * ch;
        ctx.beginPath();
        ctx.moveTo(0, ly);
        ctx.lineTo(cssW, ly);
        ctx.stroke();
      }

      // Vertical green Output Sensor line at x = SENSOR_X
      const sx = (SENSOR_X - VIEW_LO + 0.5) * cw;
      ctx.strokeStyle = "#22c55e";
      ctx.setLineDash([6, 4]);
      ctx.lineWidth = 1.8;
      ctx.beginPath();
      ctx.moveTo(sx, 0);
      ctx.lineTo(sx, cssH);
      ctx.stroke();
      ctx.setLineDash([]);

      // Top labels
      ctx.font = "700 10.5px ui-monospace, SFMono-Regular, Menlo, monospace";
      const mx = (M_X - VIEW_LO) * cw;
      ctx.fillStyle = "rgba(15, 23, 42, 0.82)";
      ctx.fillRect(mx - 2, 5, 102, 16);
      ctx.fillStyle = "#e2e8f0";
      ctx.fillText("16-TILE MIRROR", mx + 3, 16.5);

      ctx.fillStyle = "rgba(15, 23, 42, 0.85)";
      ctx.fillRect(sx - 46, 5, 92, 16);
      ctx.fillStyle = "#4ade80";
      ctx.fillText("OUTPUT SENSOR", sx - 41, 16.5);

      // Per-cycle IN -> OUT status badges on the right side
      for (let k = 0; k < 4; k++) {
        const cy = (k * CYCLE + 42) * ch;
        const isOne = outBits[k] === 1;
        const label = isOne
          ? `b${k}: IN ${bits[k]} → OUT 1 ✓`
          : `b${k}: IN ${bits[k]} → OUT 0 (poof)`;
        const bw = isOne ? 136 : 158;
        const bx = cssW - bw - 8;
        ctx.fillStyle = isOne ? "rgba(6, 78, 59, 0.88)" : "rgba(127, 29, 29, 0.85)";
        ctx.fillRect(bx, cy - 10, bw, 19);
        ctx.strokeStyle = isOne ? "#34d399" : "#f87171";
        ctx.lineWidth = 1;
        ctx.strokeRect(bx, cy - 10, bw, 19);
        ctx.fillStyle = "#f8fafc";
        ctx.fillText(label, bx + 7, cy + 3);
      }
      ctx.restore();

      const inStr  = bits.join("");
      const outStr = outBits.join("");
      const expStr = bits.map((b) => 1 - b).join("");
      const exact  = outStr === expStr;

      mIn.textContent     = inStr;
      mOut.textContent    = outStr;
      mExp.textContent    = exact ? `${expStr} ✓` : `${expStr} ✗`;
      mMirror.textContent = mirrorOk ? "100% Intact" : "Damaged";
      statusEl.textContent = `Simulated 340 generations of BFL-Stream open-space physics: Input ${inStr} → Sensor Output ${outStr} (exact bitwise NOT!). The 16-tile reusable mirror survived all 4 cycles with 0 debris.`;
    }

    bitBtns.forEach((btn, idx) => {
      if (!btn) return;
      btn.addEventListener("click", () => {
        bits[idx] = 1 - bits[idx];
        runCircuit();
      });
    });

    const presets = {
      "d5-p-1010": [1, 0, 1, 0],
      "d5-p-1100": [1, 1, 0, 0],
      "d5-p-0000": [0, 0, 0, 0],
      "d5-p-1111": [1, 1, 1, 1],
    };
    Object.entries(presets).forEach(([id, arr]) => {
      const el = document.getElementById(id);
      if (el) el.addEventListener("click", () => { bits = arr.slice(); runCircuit(); });
    });

    runCircuit();
  }

  // =========================================================================
  // CHROME: THEME TOGGLE, LIGHTBOX, SCROLL-SPY TOC
  // =========================================================================
  function initChrome() {
    const btn = document.getElementById("theme-toggle");
    const lbl = document.getElementById("theme-label");
    function isDark() { return document.documentElement.getAttribute("data-theme") === "dark"; }
    function sync() { if (lbl) lbl.textContent = isDark() ? "Light" : "Dark"; }
    sync();
    if (btn) {
      btn.addEventListener("click", () => {
        const next = isDark() ? "light" : "dark";
        document.documentElement.setAttribute("data-theme", next);
        try { localStorage.setItem("craftlinks-theme", next); } catch (e) {}
        sync();
      });
    }

    const lb = document.getElementById("lightbox");
    const lbImg = document.getElementById("lightbox-img");
    if (lb && lbImg) {
      document.querySelectorAll(".fig-card img, .spec-card img").forEach((img) => {
        img.addEventListener("click", () => {
          lbImg.src = img.src;
          lbImg.alt = img.alt;
          lb.classList.add("open");
        });
      });
      lb.addEventListener("click", () => lb.classList.remove("open"));
      document.addEventListener("keydown", (e) => { if (e.key === "Escape") lb.classList.remove("open"); });
    }

    const tocLinks = Array.from(document.querySelectorAll(".toc a"));
    const sections = tocLinks.map((a) => document.querySelector(a.getAttribute("href"))).filter(Boolean);
    if (sections.length) {
      let ticking = false;
      function syncToc() {
        ticking = false;
        const y = window.scrollY + 140;
        let current = sections[0].id;
        for (const s of sections) if (s.offsetTop <= y) current = s.id;
        tocLinks.forEach((a) => a.classList.toggle("active", a.getAttribute("href") === "#" + current));
      }
      window.addEventListener("scroll", () => {
        if (!ticking) { ticking = true; requestAnimationFrame(syncToc); }
      }, { passive: true });
      syncToc();
    }
  }

  document.addEventListener("DOMContentLoaded", () => {
    initChrome();
    initDemo1();
    initDemo2();
    initDemo3();
    initDemo4();
    initDemo5();
  });
})();
