/* moLink hero — WebGL 3D "link lattice": a slowly turning sphere of nodes and
   light edges with data pulses travelling along the links. No dependencies. */
(function () {
  'use strict';
  const canvas = document.getElementById('hero3d');
  if (!canvas) return;

  const reduced = window.matchMedia('(prefers-reduced-motion: reduce)').matches;
  const gl = canvas.getContext('webgl', { alpha: true, antialias: true, premultipliedAlpha: false }) ||
             canvas.getContext('experimental-webgl', { alpha: true, antialias: true });
  if (!gl) { canvas.style.display = 'none'; return; }

  /* ---------- deterministic PRNG ---------- */
  function mulberry32(a) {
    return function () {
      a |= 0; a = (a + 0x6d2b79f5) | 0;
      let t = Math.imul(a ^ (a >>> 15), 1 | a);
      t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
      return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
    };
  }
  const rnd = mulberry32(20261221);

  /* ---------- geometry ---------- */
  const nodes = [];   // [x,y,z]
  const phases = [];  // per-node phase
  const edges = [];   // [i, j, phase]

  // Fibonacci sphere with slight jitter
  const N = 170;
  const ga = Math.PI * (3 - Math.sqrt(5));
  for (let i = 0; i < N; i++) {
    const y = 1 - (i / (N - 1)) * 2;
    const r = Math.sqrt(Math.max(0, 1 - y * y));
    const th = ga * i;
    const jitter = 0.055;
    const rad = 1 + (rnd() - 0.5) * 0.12;
    nodes.push([
      Math.cos(th) * r * rad + (rnd() - 0.5) * jitter,
      y * rad + (rnd() - 0.5) * jitter,
      Math.sin(th) * r * rad + (rnd() - 0.5) * jitter,
    ]);
    phases.push(rnd());
  }
  // edges between nearby nodes
  const maxD = 0.36, maxD2 = maxD * maxD;
  for (let i = 0; i < N; i++) {
    for (let j = i + 1; j < N; j++) {
      const dx = nodes[i][0] - nodes[j][0], dy = nodes[i][1] - nodes[j][1], dz = nodes[i][2] - nodes[j][2];
      const d2 = dx * dx + dy * dy + dz * dz;
      if (d2 < maxD2) {
        let p = (phases[i] + phases[j]) * 0.5 + 0.17 * rnd();
        p -= Math.floor(p);
        edges.push([i, j, p]);
      }
    }
  }
  // two tilted orbit rings
  function addRing(radius, tilt, yaw, count) {
    const start = nodes.length;
    const ct = Math.cos(tilt), st = Math.sin(tilt), cy = Math.cos(yaw), sy = Math.sin(yaw);
    for (let k = 0; k < count; k++) {
      const a = (k / count) * Math.PI * 2;
      let x = Math.cos(a) * radius, y = 0, z = Math.sin(a) * radius;
      // tilt around X then yaw around Y
      const y1 = y * ct - z * st, z1 = y * st + z * ct;
      const x2 = x * cy + z1 * sy, z2 = -x * sy + z1 * cy;
      nodes.push([x2, y1, z2]);
      phases.push(k / count);
    }
    for (let k = 0; k < count; k++) {
      const a = start + k, b = start + ((k + 1) % count);
      let p = (phases[a] + phases[b]) * 0.5; p -= Math.floor(p);
      edges.push([a, b, p]);
    }
  }
  addRing(1.42, 1.15, 0.35, 56);
  addRing(1.56, 0.45, -0.8, 64);

  const pointPos = new Float32Array(N * 0 + nodes.length * 3);
  const pointPhase = new Float32Array(nodes.length);
  nodes.forEach((n, i) => {
    pointPos[i * 3] = n[0]; pointPos[i * 3 + 1] = n[1]; pointPos[i * 3 + 2] = n[2];
    pointPhase[i] = phases[i];
  });
  const linePos = new Float32Array(edges.length * 6);
  const linePhase = new Float32Array(edges.length * 2);
  edges.forEach((e, k) => {
    const a = nodes[e[0]], b = nodes[e[1]];
    linePos.set(a, k * 6); linePos.set(b, k * 6 + 3);
    linePhase[k * 2] = e[2]; linePhase[k * 2 + 1] = e[2];
  });

  /* ---------- shaders ---------- */
  const PREC = 'precision mediump float;\n';
  const ROT = `
    mat3 rotY(float a){ float c=cos(a), s=sin(a); return mat3(c,0.0,-s, 0.0,1.0,0.0, s,0.0,c); }
    mat3 rotX(float a){ float c=cos(a), s=sin(a); return mat3(1.0,0.0,0.0, 0.0,c,s, 0.0,-s,c); }
  `;
  const VERT = `
    attribute vec3 aPos;
    attribute float aPhase;
    uniform float uTime, uYaw, uPitch, uAspect, uPointSize, uLineMode;
    varying float vFade; varying float vPulse; varying float vMix;
    ${ROT}
    void main() {
      vec3 p = rotX(uPitch) * rotY(uYaw) * aPos;
      float cam = 3.1;
      float persp = 1.8 / (cam - p.z);
      gl_Position = vec4(p.x * persp / uAspect, p.y * persp, 0.0, 1.0);
      float depth01 = clamp((p.z + 1.9) / 3.8, 0.0, 1.0);
      vMix = clamp((p.y + 1.9) / 3.8, 0.0, 1.0);
      vFade = smoothstep(0.15, 1.0, depth01);
      if (uLineMode > 0.5) {
        float w = sin(uTime * 1.25 + aPhase * 6.2831853);
        vPulse = 0.14 + 0.86 * pow(max(w, 0.0), 8.0);
        gl_PointSize = 1.0;
      } else {
        float tw = 0.62 + 0.38 * sin(uTime * 1.5 + aPhase * 6.2831853 * 2.0);
        vPulse = tw;
        gl_PointSize = uPointSize * persp * (0.75 + 0.55 * tw);
      }
    }
  `;
  const FRAG_POINT = `
    precision mediump float;
    varying float vFade; varying float vPulse; varying float vMix;
    uniform vec3 uColA, uColB;
    void main() {
      vec2 c = gl_PointCoord - 0.5;
      float r = length(c);
      float a = smoothstep(0.5, 0.05, r);
      a = pow(a, 2.0);
      vec3 col = mix(uColA, uColB, vMix);
      col += vec3(0.35) * (1.0 - smoothstep(0.0, 0.22, r));
      gl_FragColor = vec4(col * (0.55 + 0.75 * vPulse), a * vFade * (0.55 + 0.45 * vPulse));
    }
  `;
  const FRAG_LINE = `
    precision mediump float;
    varying float vFade; varying float vPulse; varying float vMix;
    uniform vec3 uColA, uColB;
    void main() {
      vec3 col = mix(uColA, uColB, vMix) * (0.6 + 1.4 * vPulse);
      gl_FragColor = vec4(col, (0.16 + 0.84 * vPulse) * vFade * 0.55);
    }
  `;
  function compile(type, src) {
    const s = gl.createShader(type);
    gl.shaderSource(s, src); gl.compileShader(s);
    if (!gl.getShaderParameter(s, gl.COMPILE_STATUS)) {
      console.warn('shader', gl.getShaderInfoLog(s));
      return null;
    }
    return s;
  }
  function program(vs, fs) {
    const v = compile(gl.VERTEX_SHADER, vs), f = compile(gl.FRAGMENT_SHADER, fs);
    if (!v || !f) return null;
    const p = gl.createProgram();
    gl.attachShader(p, v); gl.attachShader(p, f); gl.linkProgram(p);
    if (!gl.getProgramParameter(p, gl.LINK_STATUS)) { console.warn(gl.getProgramInfoLog(p)); return null; }
    return p;
  }
  const progPoint = program(VERT, FRAG_POINT);
  const progLine = program(VERT, FRAG_LINE);
  if (!progPoint || !progLine) { canvas.style.display = 'none'; return; }

  function makeBuf(arr) {
    const b = gl.createBuffer();
    gl.bindBuffer(gl.ARRAY_BUFFER, b);
    gl.bufferData(gl.ARRAY_BUFFER, arr, gl.STATIC_DRAW);
    return b;
  }
  const bufPointPos = makeBuf(pointPos), bufPointPhase = makeBuf(pointPhase);
  const bufLinePos = makeBuf(linePos), bufLinePhase = makeBuf(linePhase);

  const UNIFORMS = ['uTime', 'uYaw', 'uPitch', 'uAspect', 'uPointSize', 'uLineMode', 'uColA', 'uColB'];
  function locs(p) { const o = {}; UNIFORMS.forEach(n => o[n] = gl.getUniformLocation(p, n)); return o; }
  const locPoint = locs(progPoint), locLine = locs(progLine);
  const aPosPoint = gl.getAttribLocation(progPoint, 'aPos'), aPhasePoint = gl.getAttribLocation(progPoint, 'aPhase');
  const aPosLine = gl.getAttribLocation(progLine, 'aPos'), aPhaseLine = gl.getAttribLocation(progLine, 'aPhase');

  /* ---------- state ---------- */
  let W = 1, H = 1, dpr = 1;
  let yaw = 0.6, pitch = 0.35;
  let mouseYaw = 0, mousePitch = 0, tYaw = 0, tPitch = 0;
  let running = true, raf = 0, last = 0, t = 0;

  function resize() {
    const rect = canvas.getBoundingClientRect();
    W = Math.max(1, rect.width); H = Math.max(1, rect.height);
    dpr = Math.min(window.devicePixelRatio || 1, 2);
    const w = Math.floor(W * dpr), h = Math.floor(H * dpr);
    if (canvas.width !== w || canvas.height !== h) { canvas.width = w; canvas.height = h; }
    gl.viewport(0, 0, canvas.width, canvas.height);
  }

  function bindPointAttrs() {
    gl.bindBuffer(gl.ARRAY_BUFFER, bufPointPos);
    gl.enableVertexAttribArray(aPosPoint);
    gl.vertexAttribPointer(aPosPoint, 3, gl.FLOAT, false, 0, 0);
    gl.bindBuffer(gl.ARRAY_BUFFER, bufPointPhase);
    gl.enableVertexAttribArray(aPhasePoint);
    gl.vertexAttribPointer(aPhasePoint, 1, gl.FLOAT, false, 0, 0);
  }
  function bindLineAttrs() {
    gl.bindBuffer(gl.ARRAY_BUFFER, bufLinePos);
    gl.enableVertexAttribArray(aPosLine);
    gl.vertexAttribPointer(aPosLine, 3, gl.FLOAT, false, 0, 0);
    gl.bindBuffer(gl.ARRAY_BUFFER, bufLinePhase);
    gl.enableVertexAttribArray(aPhaseLine);
    gl.vertexAttribPointer(aPhaseLine, 1, gl.FLOAT, false, 0, 0);
  }

  function draw() {
    gl.clearColor(0, 0, 0, 0);
    gl.clear(gl.COLOR_BUFFER_BIT);
    gl.disable(gl.DEPTH_TEST);
    gl.enable(gl.BLEND);
    gl.blendFunc(gl.SRC_ALPHA, gl.ONE);

    const aspect = W / H;
    const pointSize = Math.max(2.2, 3.4 * dpr * Math.min(1.25, W / 900));

    // lines
    gl.useProgram(progLine);
    gl.uniform1f(locLine.uTime, t);
    gl.uniform1f(locLine.uYaw, yaw + mouseYaw);
    gl.uniform1f(locLine.uPitch, pitch + mousePitch);
    gl.uniform1f(locLine.uAspect, aspect);
    gl.uniform1f(locLine.uPointSize, pointSize);
    gl.uniform1f(locLine.uLineMode, 1);
    gl.uniform3f(locLine.uColA, 0.13, 0.83, 0.93);
    gl.uniform3f(locLine.uColB, 0.23, 0.51, 0.96);
    bindLineAttrs();
    gl.drawArrays(gl.LINES, 0, linePos.length / 3);

    // points
    gl.useProgram(progPoint);
    gl.uniform1f(locPoint.uTime, t);
    gl.uniform1f(locPoint.uYaw, yaw + mouseYaw);
    gl.uniform1f(locPoint.uPitch, pitch + mousePitch);
    gl.uniform1f(locPoint.uAspect, aspect);
    gl.uniform1f(locPoint.uPointSize, pointSize);
    gl.uniform1f(locPoint.uLineMode, 0);
    gl.uniform3f(locPoint.uColA, 0.25, 0.90, 0.98);
    gl.uniform3f(locPoint.uColB, 0.45, 0.62, 1.0);
    bindPointAttrs();
    gl.drawArrays(gl.POINTS, 0, pointPos.length / 3);
  }

  function frame(now) {
    if (!running) return;
    raf = requestAnimationFrame(frame);
    if (!last) last = now;
    const dt = Math.min(0.05, (now - last) / 1000);
    last = now;
    t += dt;
    yaw += dt * 0.085;
    pitch = 0.32 + Math.sin(t * 0.18) * 0.10;
    // ease mouse parallax
    mouseYaw += (tYaw - mouseYaw) * Math.min(1, dt * 3.5);
    mousePitch += (tPitch - mousePitch) * Math.min(1, dt * 3.5);
    draw();
  }

  function start() {
    if (reduced) { resize(); draw(); return; }
    if (!raf) { last = 0; raf = requestAnimationFrame(frame); }
  }
  function stop() { running = false; if (raf) cancelAnimationFrame(raf); raf = 0; running = true; }

  /* ---------- wiring ---------- */
  resize();
  window.addEventListener('resize', () => { resize(); if (reduced) draw(); });

  const hero = canvas.closest('.hero') || canvas.parentElement;
  hero.addEventListener('pointermove', (e) => {
    const r = hero.getBoundingClientRect();
    const px = (e.clientX - r.left) / r.width - 0.5;
    const py = (e.clientY - r.top) / r.height - 0.5;
    tYaw = px * 0.7; tPitch = -py * 0.45;
  });
  hero.addEventListener('pointerleave', () => { tYaw = 0; tPitch = 0; });

  if ('IntersectionObserver' in window) {
    new IntersectionObserver((entries) => {
      entries.forEach((en) => { if (en.isIntersecting) start(); else stop(); });
    }, { threshold: 0.01 }).observe(canvas);
  } else { start(); }
  document.addEventListener('visibilitychange', () => {
    if (document.hidden) { stop(); } else { start(); }
  });
  start();
})();
