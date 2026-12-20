/* moLink hero — ray-traced "tech globe": a shaded sphere with procedural
   continents, lat/lon grid, atmosphere rim and scan sweep (single fragment
   shader raymarch), plus glowing arcs and signal packets flying between
   nodes. Click the globe to start a connection to a random node. No deps. */
(function () {
  'use strict';
  const canvas = document.getElementById('hero3d');
  if (!canvas) return;

  const reduced = window.matchMedia('(prefers-reduced-motion: reduce)').matches;
  const gl = canvas.getContext('webgl', { alpha: true, antialias: true, premultipliedAlpha: true }) ||
             canvas.getContext('experimental-webgl', { alpha: true, antialias: true });
  if (!gl) { canvas.style.display = 'none'; return; }

  const D = 3.0;                       // camera distance from globe centre

  /* ---------- small math helpers ---------- */
  function rotYv(p, a) { const c = Math.cos(a), s = Math.sin(a); return [p[0] * c + p[2] * s, p[1], -p[0] * s + p[2] * c]; }
  function rotXv(p, a) { const c = Math.cos(a), s = Math.sin(a); return [p[0], p[1] * c - p[2] * s, p[1] * s + p[2] * c]; }
  function toView(local, yaw, tilt) { return rotXv(rotYv(local, yaw), tilt); }
  function norm(p) { const l = Math.hypot(p[0], p[1], p[2]) || 1; return [p[0] / l, p[1] / l, p[2] / l]; }
  function mulberry32(a) {
    return function () {
      a |= 0; a = (a + 0x6d2b79f5) | 0;
      let t = Math.imul(a ^ (a >>> 15), 1 | a);
      t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
      return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
    };
  }
  const rnd = mulberry32(20261221);

  /* ---------- node cloud on the unit sphere ---------- */
  const NODES = 64;
  const nodes = [];
  const ga = Math.PI * (3 - Math.sqrt(5));
  for (let i = 0; i < NODES; i++) {
    const y = 1 - (i / (NODES - 1)) * 2;
    const r = Math.sqrt(Math.max(0, 1 - y * y));
    const th = ga * i + 0.35;
    nodes.push([Math.cos(th) * r, y, Math.sin(th) * r]);
  }

  /* ---------- orbit rings ---------- */
  const RINGS = [];
  function addOrbit(radius, tx, ty, speed) {
    const pts = [], N = 128;
    for (let i = 0; i < N; i++) {
      const a = (i / N) * Math.PI * 2;
      pts.push(rotXv(rotYv([Math.cos(a) * radius, 0, Math.sin(a) * radius], ty), tx));
    }
    RINGS.push({ pts: pts, radius: radius, tx: tx, ty: ty, speed: speed });
  }
  addOrbit(1.34, 1.05, 0.4, 0.30);
  addOrbit(1.62, -0.62, -0.85, -0.20);

  /* ---------- shaders ---------- */
  function compile(type, src) {
    const s = gl.createShader(type);
    gl.shaderSource(s, src); gl.compileShader(s);
    if (!gl.getShaderParameter(s, gl.COMPILE_STATUS)) { console.warn('shader', gl.getShaderInfoLog(s)); return null; }
    return s;
  }
  function link(vsSrc, fsSrc) {
    const v = compile(gl.VERTEX_SHADER, vsSrc), f = compile(gl.FRAGMENT_SHADER, fsSrc);
    if (!v || !f) return null;
    const p = gl.createProgram();
    gl.attachShader(p, v); gl.attachShader(p, f); gl.linkProgram(p);
    if (!gl.getProgramParameter(p, gl.LINK_STATUS)) { console.warn('link', gl.getProgramInfoLog(p)); return null; }
    return p;
  }

  const VS_QUAD = 'attribute vec2 aQuad; void main(){ gl_Position = vec4(aQuad, 0.0, 1.0); }';
  const FS_GLOBE = `
precision highp float;
uniform vec2 uRes, uCenter;
uniform float uRadius, uYaw, uTilt, uTime;
uniform vec3 uLight;
uniform sampler2D uLand;
uniform float uHasLand;
const float D = 3.0;

float hash21(vec2 p){ p = fract(p * vec2(123.34, 456.21)); p += dot(p, p + 45.32); return fract(p.x * p.y); }
float hash31(vec3 p){ p = fract(p * 0.3183099 + 0.1); p *= 17.0; return fract(p.x * p.y * p.z * (p.x + p.y + p.z)); }
float vnoise(vec3 x){
  vec3 i = floor(x), f = fract(x); f = f * f * (3.0 - 2.0 * f);
  return mix(mix(mix(hash31(i), hash31(i + vec3(1,0,0)), f.x),
                 mix(hash31(i + vec3(0,1,0)), hash31(i + vec3(1,1,0)), f.x), f.y),
             mix(mix(hash31(i + vec3(0,0,1)), hash31(i + vec3(1,0,1)), f.x),
                 mix(hash31(i + vec3(0,1,1)), hash31(i + vec3(1,1,1)), f.x), f.y), f.z);
}
float fbm(vec3 p){
  float a = 0.5, s = 0.0;
  for (int i = 0; i < 3; i++) { s += a * vnoise(p); p = p * 2.07 + vec3(3.1, 1.7, 5.3); a *= 0.5; }
  return s;
}
mat3 rotY(float a){ float c = cos(a), s = sin(a); return mat3(c,0.0,-s, 0.0,1.0,0.0, s,0.0,c); }
mat3 rotX(float a){ float c = cos(a), s = sin(a); return mat3(1.0,0.0,0.0, 0.0,c,s, 0.0,-s,c); }

void main(){
  vec2 p = vec2(gl_FragCoord.x, uRes.y - gl_FragCoord.y);   // px from top-left
  vec2 q = (p - uCenter) / uRadius; q.y = -q.y;
  vec3 ro = vec3(0.0, 0.0, D);
  vec3 rd = normalize(vec3(q, -D));

  // star field
  vec2 sg = floor(p / 3.0);
  float sh = hash21(sg);
  vec3 col = vec3(0.0);
  float alpha = 0.0;
  if (sh > 0.9965) {
    float tw = 0.55 + 0.45 * sin(uTime * (0.8 + sh) + sh * 47.0);
    vec3 sc = mix(vec3(0.40, 0.78, 0.95), vec3(0.80, 0.62, 1.0), hash21(sg + 7.0));
    col += sc * tw * 0.55;
    alpha = max(alpha, 0.55 * tw);
  }

  float b = dot(ro, rd);
  float c = dot(ro, ro) - 1.0;
  float disc = b * b - c;
  float dmin = length(ro - rd * dot(ro, rd));

  if (disc > 0.0) {
    float t = -b - sqrt(disc);
    vec3 pw = ro + rd * t;
    vec3 n = normalize(pw);
    vec3 v = normalize(ro - pw);
    vec3 L = normalize(uLight);

    mat3 inv = rotY(-uYaw) * rotX(-uTilt);
    vec3 lp = inv * n;
    float lat = asin(clamp(lp.y, -1.0, 1.0));
    float lon = -atan(lp.z, lp.x);

    // real continents from an equirectangular land mask
    vec2 uv = vec2(lon / 6.2831853 + 0.5, 1.0 - (lat / 3.14159265 + 0.5));
    uv.x = clamp(uv.x, 0.002, 0.998);
    uv.y = clamp(uv.y, 0.004, 0.996);
    float lt = texture2D(uLand, uv).r;
    float land;
    float coast = 0.0;
    if (uHasLand > 0.5) {
      land = smoothstep(0.38, 0.62, lt);
      float e = 0.0035;
      float cx2 = texture2D(uLand, uv + vec2(e, 0.0)).r;
      float cy2 = texture2D(uLand, uv + vec2(0.0, e)).r;
      coast = clamp((abs(lt - cx2) + abs(lt - cy2)) * 2.2, 0.0, 1.0);
    } else {
      float nz = fbm(lp * 1.85 + vec3(2.7, 5.1, 1.3));
      land = smoothstep(0.495, 0.545, nz);
    }

    vec3 ocean = vec3(0.005, 0.024, 0.048);
    vec3 landC = vec3(0.026, 0.095, 0.125);
    float tex = 0.86 + 0.26 * vnoise(lp * 6.0);
    vec3 base = mix(ocean, landC * tex, land);

    // crisp lat/lon wireframe: 15 deg major + 5 deg minor
    float stepA = 3.14159265 / 12.0;
    float cl = max(0.18, cos(lat));
    float fl = fract(lat / stepA), fo = fract(lon / stepA);
    float dlat = min(fl, 1.0 - fl) * stepA;
    float dlon = min(fo, 1.0 - fo) * stepA * cl;
    float major = max(1.0 - smoothstep(0.0, 0.0085, dlat), 1.0 - smoothstep(0.0, 0.0085, dlon));
    float stepB = stepA / 3.0;
    float fbl = fract(lat / stepB), fbo = fract(lon / stepB);
    float dlatB = min(fbl, 1.0 - fbl) * stepB;
    float dlonB = min(fbo, 1.0 - fbo) * stepB * cl;
    float minor = max(1.0 - smoothstep(0.0, 0.0038, dlatB), 1.0 - smoothstep(0.0, 0.0038, dlonB));
    float polarFade = smoothstep(0.05, 0.35, cos(lat));
    base += major * vec3(0.10, 0.55, 0.68) * 0.46;
    base += minor * polarFade * vec3(0.05, 0.30, 0.40) * 0.30;

    // fine micro-dot matrix inside land cells (crisp, small)
    vec2 cell = vec2(lon, lat) / (stepA / 6.0);
    vec2 fc = fract(cell) - 0.5;
    float dm = 1.0 - smoothstep(0.11, 0.17, length(fc));
    base += land * dm * vec3(0.28, 0.82, 0.95) * 0.46;

    // glowing coastline (thin core + soft halo)
    float cline = smoothstep(0.16, 0.55, coast);
    base += cline * vec3(0.40, 0.95, 1.0) * 0.95;
    base += coast * vec3(0.08, 0.35, 0.46) * 0.35;

    // thin bright radar sweep
    float sweep = exp(-pow((lat - sin(uTime * 0.33) * 1.25) * 24.0, 2.0));
    base += sweep * vec3(0.22, 0.80, 1.0) * 0.45;

    // lighting: hard-ish terminator, lambert + blinn spec, strong fresnel rim
    float ndl = max(dot(n, L), 0.0);
    float day = smoothstep(0.0, 0.42, ndl);
    col = base * (0.14 + 1.20 * day);
    float spec = pow(max(dot(normalize(L + v), n), 0.0), 64.0) * 0.6;
    col += spec * vec3(0.72, 0.92, 1.0) * day;
    float rim = pow(1.0 - max(dot(n, v), 0.0), 2.6);
    col += rim * vec3(0.10, 0.62, 0.85) * (0.45 + 0.55 * day);
    col += vec3(0.008, 0.03, 0.06) * (1.0 - day);
    alpha = 1.0;
  } else {
    // atmosphere halo outside the sphere
    float h = exp(-(dmin - 1.0) * 8.5);
    col += vec3(0.05, 0.34, 0.50) * h * 0.55;
    col += vec3(0.10, 0.30, 0.60) * exp(-(dmin - 1.0) * 2.2) * 0.10;
    alpha = clamp(alpha + h * 0.60, 0.0, 1.0);
  }

  col *= alpha;
  gl_FragColor = vec4(col, alpha);
}
`;

  const VS_TOOL = `
attribute vec3 aPos;
attribute float aSize, aAlpha;
attribute vec3 aColor;
uniform vec2 uRes, uCenter;
uniform float uRadius, uDpr;
varying float vAlpha;
varying vec3 vColor;
const float D = 3.0;
void main(){
  float k = D / (D - aPos.z);
  vec2 p = vec2(uCenter.x + uRadius * aPos.x * k, uCenter.y - uRadius * aPos.y * k);
  vec2 ndc = vec2(p.x / uRes.x * 2.0 - 1.0, 1.0 - p.y / uRes.y * 2.0);
  gl_Position = vec4(ndc, 0.0, 1.0);
  gl_PointSize = aSize * uDpr * k;
  vAlpha = aAlpha;
  vColor = aColor;
}
`;
  const FS_POINT = `
precision mediump float;
varying float vAlpha; varying vec3 vColor;
void main(){
  vec2 c = gl_PointCoord - 0.5;
  float r = length(c);
  float a = smoothstep(0.5, 0.05, r);
  a = a * a;
  vec3 col = vColor * (1.0 + 1.6 * (1.0 - smoothstep(0.0, 0.25, r)));
  gl_FragColor = vec4(col * vAlpha * a, vAlpha * a);
}
`;
  const FS_LINE = `
precision mediump float;
varying float vAlpha; varying vec3 vColor;
void main(){ gl_FragColor = vec4(vColor * vAlpha, vAlpha); }
`;

  const progGlobe = link(VS_QUAD, FS_GLOBE);
  const progPoint = link(VS_TOOL, FS_POINT);
  const progLine = link(VS_TOOL, FS_LINE);
  if (!progGlobe || !progPoint || !progLine) { canvas.style.display = 'none'; return; }

  /* ---------- buffers ---------- */
  const quadBuf = gl.createBuffer();
  gl.bindBuffer(gl.ARRAY_BUFFER, quadBuf);
  gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-1, -1, 1, -1, -1, 1, 1, 1]), gl.STATIC_DRAW);

  const MAXV = 3200;                    // vertices per dynamic batch
  const STRIDE = 8;                     // pos3 + size + alpha + color3
  const dynData = new Float32Array(MAXV * STRIDE);
  const dynBuf = gl.createBuffer();
  gl.bindBuffer(gl.ARRAY_BUFFER, dynBuf);
  gl.bufferData(gl.ARRAY_BUFFER, dynData.byteLength, gl.DYNAMIC_DRAW);

  // land mask texture (equirectangular, north at top)
  const landTex = gl.createTexture();
  let landReady = false;
  gl.bindTexture(gl.TEXTURE_2D, landTex);
  gl.texImage2D(gl.TEXTURE_2D, 0, gl.LUMINANCE, 1, 1, 0, gl.LUMINANCE, gl.UNSIGNED_BYTE, new Uint8Array([0]));
  gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
  gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
  gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
  gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
  (function () {
    const img = new Image();
    img.onload = function () {
      gl.bindTexture(gl.TEXTURE_2D, landTex);
      gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, false);
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.LUMINANCE, gl.LUMINANCE, gl.UNSIGNED_BYTE, img);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR_MIPMAP_LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
      gl.generateMipmap(gl.TEXTURE_2D);
      landReady = true;
    };
    img.src = 'media/earth-mask.png';
  })();

  /* ---------- uniforms ---------- */
  const gU = {
    res: gl.getUniformLocation(progGlobe, 'uRes'), center: gl.getUniformLocation(progGlobe, 'uCenter'),
    radius: gl.getUniformLocation(progGlobe, 'uRadius'), yaw: gl.getUniformLocation(progGlobe, 'uYaw'),
    tilt: gl.getUniformLocation(progGlobe, 'uTilt'), time: gl.getUniformLocation(progGlobe, 'uTime'),
    light: gl.getUniformLocation(progGlobe, 'uLight'),
    land: gl.getUniformLocation(progGlobe, 'uLand'), hasLand: gl.getUniformLocation(progGlobe, 'uHasLand')
  };
  const quadLoc = gl.getAttribLocation(progGlobe, 'aQuad');
  function toolLocs(p) {
    return {
      res: gl.getUniformLocation(p, 'uRes'), center: gl.getUniformLocation(p, 'uCenter'),
      radius: gl.getUniformLocation(p, 'uRadius'), dpr: gl.getUniformLocation(p, 'uDpr'),
      pos: gl.getAttribLocation(p, 'aPos'), size: gl.getAttribLocation(p, 'aSize'),
      alpha: gl.getAttribLocation(p, 'aAlpha'), color: gl.getAttribLocation(p, 'aColor')
    };
  }
  const pU = toolLocs(progPoint), lU = toolLocs(progLine);

  /* ---------- state ---------- */
  let W = 1, H = 1, dpr = 1, cx = 1, cy = 1, R = 1;
  let yaw = 0.4, tiltBase = 0.38, tiltOff = 0, t = 0, running = true, raf = 0, last = 0;
  let yawVel = 0, tiltVel = 0;
  function viewYaw() { return yaw + parallax.x; }
  function viewTilt() { return tiltBase + tiltOff + parallax.y; }
  const parallax = { x: 0, y: 0, tx: 0, ty: 0 };
  const ARC_LIFE = 5.2;
  let arcs = [];             // {a, b, t0}
  let ring = [];             // click ring pulses: {p, t0}
  let lastAuto = 0;

  function layout() {
    const rect = canvas.getBoundingClientRect();
    W = Math.max(1, Math.round(rect.width)); H = Math.max(1, Math.round(rect.height));
    dpr = Math.min(window.devicePixelRatio || 1, 1.5);
    const pw = Math.round(W * dpr), ph = Math.round(H * dpr);
    if (canvas.width !== pw || canvas.height !== ph) { canvas.width = pw; canvas.height = ph; }
    if (W > 900) { cx = W * 0.70; cy = H * 0.50; R = Math.min(H * 0.34, W * 0.22); }
    else { cx = W * 0.5; cy = Math.min(H * 0.30, W * 0.5); R = Math.min(W * 0.36, H * 0.26); }
  }

  function slerp(a, b, s) {
    let d = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    d = Math.max(-1, Math.min(1, d));
    const om = Math.acos(d);
    if (om < 1e-4) return a.slice();
    const so = Math.sin(om);
    const k1 = Math.sin((1 - s) * om) / so, k2 = Math.sin(s * om) / so;
    return [a[0] * k1 + b[0] * k2, a[1] * k1 + b[1] * k2, a[2] * k1 + b[2] * k2];
  }
  function arcHeight(a, b) {
    const d = Math.max(-1, Math.min(1, a[0] * b[0] + a[1] * b[1] + a[2] * b[2]));
    return 0.10 + 0.30 * (Math.acos(d) / Math.PI);
  }

  /* ---------- tool geometry builder ---------- */
  let lineVerts = [];   // LINES pairs (8 floats per vertex)
  let pointVerts = [];
  function pushVert(arr, pos, size, alpha, r, g, b) {
    arr.push(pos[0], pos[1], pos[2], size, alpha, r, g, b);
  }
  function bindToolAttrs(p, loc) {
    const B = STRIDE * 4;
    gl.bindBuffer(gl.ARRAY_BUFFER, dynBuf);
    gl.enableVertexAttribArray(loc.pos); gl.vertexAttribPointer(loc.pos, 3, gl.FLOAT, false, B, 0);
    gl.enableVertexAttribArray(loc.size); gl.vertexAttribPointer(loc.size, 1, gl.FLOAT, false, B, 12);
    gl.enableVertexAttribArray(loc.alpha); gl.vertexAttribPointer(loc.alpha, 1, gl.FLOAT, false, B, 16);
    gl.enableVertexAttribArray(loc.color); gl.vertexAttribPointer(loc.color, 3, gl.FLOAT, false, B, 20);
  }

  /* ---------- per-frame geometry ---------- */
  const SEG = 44;
  function buildTools() {
    lineVerts = []; pointVerts = [];
    const now = t;
    arcs = arcs.filter((a) => now - a.t0 < ARC_LIFE);

    // static nodes
    for (let i = 0; i < nodes.length; i++) {
      const v = toView(nodes[i], viewYaw(), viewTilt());
      const vis = v[2] < 0 ? 0.12 : 1.0;
      const tw = 0.55 + 0.45 * Math.sin(t * 1.6 + i * 1.7);
      pushVert(pointVerts, v, 5.2, (0.35 + 0.45 * tw) * vis, 0.22, 0.85, 0.95);
    }

    // orbit rings + satellites
    for (const rg of RINGS) {
      const pts = rg.pts;
      for (let i = 0; i < pts.length; i++) {
        const a = toView(pts[i], viewYaw(), viewTilt());
        const b = toView(pts[(i + 1) % pts.length], viewYaw(), viewTilt());
        const occ = (a[2] < 0 && (a[0] * a[0] + a[1] * a[1]) < 1.0) ? 0.10 : 1.0;
        pushVert(lineVerts, a, 1, 0.30 * occ, 0.24, 0.66, 0.86);
        pushVert(lineVerts, b, 1, 0.30 * occ, 0.24, 0.66, 0.86);
      }
      const ang = t * rg.speed;
      const sp = rotXv(rotYv([Math.cos(ang) * rg.radius, 0, Math.sin(ang) * rg.radius], rg.ty), rg.tx);
      const sv = toView(sp, viewYaw(), viewTilt());
      const socc = (sv[2] < 0 && (sv[0] * sv[0] + sv[1] * sv[1]) < 1.0) ? 0.10 : 1.0;
      pushVert(pointVerts, sv, 8, 0.95 * socc, 0.80, 0.98, 1.0);
      pushVert(pointVerts, sv, 22, 0.36 * socc, 0.35, 0.75, 1.0);
    }

    // arcs
    for (const arc of arcs) {
      const age = now - arc.t0;
      const fade = age < 0.25 ? Math.max(0, age / 0.25) : (age > ARC_LIFE - 1.0 ? Math.max(0, (ARC_LIFE - age) / 1.0) : 1);
      const h = arcHeight(arc.a, arc.b);
      const T = 1.15, Rr = 0.85, gap = 0.35, cycle = T + gap + Rr + gap;
      const phase = age % cycle;
      let pktS = -1, replyS = -1;
      if (phase < T) pktS = phase / T;
      else if (phase > T + gap && phase < T + gap + Rr) replyS = (phase - T - gap) / Rr;

      let prev = null;
      for (let i = 0; i <= SEG; i++) {
        const s = i / SEG;
        const base = slerp(arc.a, arc.b, s);
        const lift = 1.0 + h * Math.sin(Math.PI * s);
        const v = toView([base[0] * lift, base[1] * lift, base[2] * lift], viewYaw(), viewTilt());
        const occ = (v[2] < 0 && (v[0] * v[0] + v[1] * v[1]) < 1.0) ? 0.07 : 1.0;
        let bright = 0.10;
        if (pktS >= 0) {
          const trail = Math.exp(-Math.pow((s - pktS) / 0.10, 2));
          const head = Math.exp(-Math.pow((s - pktS) / 0.022, 2));
          bright = Math.max(bright, 0.20 + 1.3 * trail + 1.8 * head);
        }
        if (replyS >= 0) {
          const sr = 1 - replyS;
          const trail = Math.exp(-Math.pow((s - sr) / 0.085, 2));
          bright = Math.max(bright, 0.18 + 1.15 * trail);
        }
        const al = Math.min(1.0, bright * fade) * occ;
        const col = [0.28 + 0.5 * Math.min(1, bright), 0.86, 0.97];
        if (prev) {
          pushVert(lineVerts, prev.v, 1, prev.al, prev.c[0], prev.c[1], prev.c[2]);
          pushVert(lineVerts, v, 1, al, col[0], col[1], col[2]);
        }
        prev = { v, al, c: col };
      }

      // packets as glowing points
      function packetPoint(s, dir) {
        if (s < 0 || s > 1) return;
        for (let k = 0; k < 3; k++) {
          const sk = Math.max(0, s - dir * k * 0.035);
          const b2 = slerp(arc.a, arc.b, sk);
          const l2 = 1.0 + h * Math.sin(Math.PI * sk);
          const vv = toView([b2[0] * l2, b2[1] * l2, b2[2] * l2], viewYaw(), viewTilt());
          const occ = (vv[2] < 0 && (vv[0] * vv[0] + vv[1] * vv[1]) < 1.0) ? 0.12 : 1.0;
          pushVert(pointVerts, vv, k === 0 ? 11 : 6, (k === 0 ? 1.0 : 0.5) * fade * occ, 0.78, 0.97, 1.0);
        }
      }
      if (pktS >= 0) packetPoint(pktS, 1);
      if (replyS >= 0) packetPoint(1 - replyS, -1);

      // endpoint halo pulses
      const va = toView(arc.a, viewYaw(), viewTilt());
      const vb = toView(arc.b, viewYaw(), viewTilt());
      const pu = 0.5 + 0.5 * Math.sin(t * 4.0);
      pushVert(pointVerts, va, 16 + 6 * pu, 0.35 * fade, 0.25, 0.9, 1.0);
      pushVert(pointVerts, vb, 16 + 6 * pu, 0.35 * fade, 0.45, 0.65, 1.0);
    }

    // click ripples
    ring = ring.filter((r) => now - r.t0 < 1.2);
    for (const r of ring) {
      const k = (now - r.t0) / 1.2;
      const v = toView(r.p, viewYaw(), viewTilt());
      pushVert(pointVerts, v, 10 + 46 * k, (1 - k) * 0.8, 0.5, 0.95, 1.0);
    }
  }

  /* ---------- render ---------- */
  function drawGlobe() {
    gl.useProgram(progGlobe);
    gl.disable(gl.BLEND);
    gl.bindBuffer(gl.ARRAY_BUFFER, quadBuf);
    gl.enableVertexAttribArray(quadLoc);
    gl.vertexAttribPointer(quadLoc, 2, gl.FLOAT, false, 0, 0);
    gl.uniform2f(gU.res, canvas.width, canvas.height);
    gl.uniform2f(gU.center, cx * dpr, cy * dpr);
    gl.uniform1f(gU.radius, R * dpr);
    gl.uniform1f(gU.yaw, viewYaw());
    gl.uniform1f(gU.tilt, viewTilt());
    gl.uniform1f(gU.time, t);
    const la = Math.sin(t * 0.12) * 0.45;
    gl.uniform3f(gU.light, -0.55 * Math.cos(la) + 0.15, 0.55, 0.72 + 0.2 * Math.sin(la));
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, landTex);
    gl.uniform1i(gU.land, 0);
    gl.uniform1f(gU.hasLand, landReady ? 1 : 0);
    gl.drawArrays(gl.TRIANGLE_STRIP, 0, 4);
    gl.disableVertexAttribArray(quadLoc);
  }

  function drawTools() {
    gl.enable(gl.BLEND);
    gl.blendFunc(gl.ONE, gl.ONE);

    if (lineVerts.length && lineVerts.length / STRIDE <= MAXV) {
      gl.useProgram(progLine);
      gl.uniform2f(lU.res, canvas.width, canvas.height);
      gl.uniform2f(lU.center, cx * dpr, cy * dpr);
      gl.uniform1f(lU.radius, R * dpr);
      gl.uniform1f(lU.dpr, dpr);
      bindToolAttrs(progLine, lU);
      dynData.set(lineVerts, 0);
      gl.bindBuffer(gl.ARRAY_BUFFER, dynBuf);
      gl.bufferSubData(gl.ARRAY_BUFFER, 0, dynData.subarray(0, lineVerts.length));
      gl.drawArrays(gl.LINES, 0, lineVerts.length / STRIDE);
    }

    if (pointVerts.length && pointVerts.length / STRIDE <= MAXV) {
      gl.useProgram(progPoint);
      gl.uniform2f(pU.res, canvas.width, canvas.height);
      gl.uniform2f(pU.center, cx * dpr, cy * dpr);
      gl.uniform1f(pU.radius, R * dpr);
      gl.uniform1f(pU.dpr, dpr);
      bindToolAttrs(progPoint, pU);
      dynData.set(pointVerts, 0);
      gl.bindBuffer(gl.ARRAY_BUFFER, dynBuf);
      gl.bufferSubData(gl.ARRAY_BUFFER, 0, dynData.subarray(0, pointVerts.length));
      gl.drawArrays(gl.POINTS, 0, pointVerts.length / STRIDE);
    }
  }

  function render() {
    gl.viewport(0, 0, canvas.width, canvas.height);
    gl.clearColor(0, 0, 0, 0);
    gl.clear(gl.COLOR_BUFFER_BIT);
    buildTools();
    drawGlobe();
    drawTools();
  }

  function frame(now) {
    if (!running) return;
    raf = requestAnimationFrame(frame);
    if (!last) last = now;
    const dt = Math.min(0.05, (now - last) / 1000);
    last = now;
    t += dt;
    yaw += dt * 0.10 + yawVel * dt;
    yawVel *= Math.exp(-dt * 2.2);
    tiltOff += tiltVel * dt;
    tiltVel *= Math.exp(-dt * 3.2);
    tiltOff = Math.max(-0.9, Math.min(0.9, tiltOff));
    parallax.x += (parallax.tx - parallax.x) * Math.min(1, dt * 3.0);
    parallax.y += (parallax.ty - parallax.y) * Math.min(1, dt * 3.0);
    if (t - lastAuto > 2.6 && arcs.length < 4) { lastAuto = t; autoArc(); }
    render();
  }

  function spawn(a, b) {
    arcs.push({ a: a.slice(), b: b.slice(), t0: t });
    if (arcs.length > 5) arcs.shift();
  }
  function autoArc() {
    const i = Math.floor(rnd() * nodes.length);
    let j = Math.floor(rnd() * nodes.length);
    if (j === i) j = (j + 7) % nodes.length;
    spawn(nodes[i], nodes[j]);
  }

  /* ---------- interaction ---------- */
  const hint = document.getElementById('globe-hint');
  let dragging = false, dragMoved = 0, lastX = 0, lastY = 0, lastT = 0, suppressClickUntil = 0;
  function pick(e) {
    const r = canvas.getBoundingClientRect();
    const px = e.clientX - r.left, py = e.clientY - r.top;
    const q = [(px - cx) / R, -(py - cy) / R];
    const rd = norm([q[0], q[1], -D]);
    const b = D * rd[2];
    const c = D * D - 1;
    const disc = b * b - c;
    if (disc <= 0) return null;
    const tt = -b - Math.sqrt(disc);
    const pw = [rd[0] * tt, rd[1] * tt, D + rd[2] * tt];
    const lx = rotXv(pw, -(viewTilt()));
    return norm(rotYv(lx, -(viewYaw())));
  }
  function onClick(e) {
    if (performance.now() < suppressClickUntil) return;
    if (e.target.closest && e.target.closest('a,button,input,textarea,select')) return;
    const local = pick(e);
    if (!local) return;
    let ni = 0, best = -2;
    for (let i = 0; i < nodes.length; i++) {
      const d = nodes[i][0] * local[0] + nodes[i][1] * local[1] + nodes[i][2] * local[2];
      if (d > best) { best = d; ni = i; }
    }
    let nj = Math.floor(rnd() * nodes.length);
    if (nj === ni) nj = (nj + 11) % nodes.length;
    ring.push({ p: local, t0: t });
    spawn(local, nodes[nj]);
    if (hint) hint.classList.add('used');
  }

  /* ---------- boot ---------- */
  layout();
  canvas.parentElement.addEventListener('click', onClick);
  window.addEventListener('resize', () => { layout(); if (reduced) render(); });

  const hero = canvas.closest('.hero') || canvas.parentElement;
  if (!reduced) {
    hero.addEventListener('pointerdown', (e) => {
      if (e.pointerType !== 'mouse' && e.pointerType !== 'pen') return;
      if (e.target.closest && e.target.closest('a,button,input,textarea,select')) return;
      dragging = true; dragMoved = 0;
      lastX = e.clientX; lastY = e.clientY; lastT = performance.now();
      hero.classList.add('dragging');
      try { hero.setPointerCapture(e.pointerId); } catch (err) {}
      e.preventDefault();
    });
    hero.addEventListener('pointermove', (e) => {
      if (dragging) {
        const now = performance.now();
        const dt = Math.max(4, now - lastT) / 1000;
        const dx = e.clientX - lastX, dy = e.clientY - lastY;
        lastX = e.clientX; lastY = e.clientY; lastT = now;
        dragMoved += Math.abs(dx) + Math.abs(dy);
        const dYaw = -dx * 0.0065;
        yaw += dYaw;
        yawVel = yawVel * 0.45 + (dYaw / dt) * 0.55;
        const dTilt = dy * 0.0045;
        tiltOff = Math.max(-0.9, Math.min(0.9, tiltOff + dTilt));
        tiltVel = tiltVel * 0.45 + (dTilt / dt) * 0.55;
        return;
      }
      if (e.pointerType !== 'mouse') return;
      const r = hero.getBoundingClientRect();
      parallax.tx = ((e.clientX - r.left) / r.width - 0.5) * 0.35;
      parallax.ty = ((e.clientY - r.top) / r.height - 0.5) * 0.15;
    });
    function endDrag(e) {
      if (!dragging) return;
      dragging = false;
      hero.classList.remove('dragging');
      if (dragMoved > 5) suppressClickUntil = performance.now() + 160;
      try { hero.releasePointerCapture(e.pointerId); } catch (err) {}
    }
    hero.addEventListener('pointerup', endDrag);
    hero.addEventListener('pointercancel', endDrag);
    hero.addEventListener('pointerleave', () => { if (!dragging) { parallax.tx = 0; parallax.ty = 0; } });
  }

  // seed arcs so the first frame already has motion
  autoArc();
  spawn(nodes[5], nodes[(5 + 23) % nodes.length]);
  arcs.forEach((a, i) => { a.t0 = -i * 1.7; });
  lastAuto = t;

  function start() { if (reduced) return; if (!raf) { last = 0; raf = requestAnimationFrame(frame); } }
  function stop() { if (raf) cancelAnimationFrame(raf); raf = 0; }

  if ('IntersectionObserver' in window) {
    new IntersectionObserver((es) => es.forEach((en) => en.isIntersecting ? start() : stop()), { threshold: 0.01 }).observe(canvas);
  } else start();
  document.addEventListener('visibilitychange', () => document.hidden ? stop() : start());
  if (reduced) { t = 1.6; arcs.forEach((a, i) => { a.t0 = -2 - i; }); render(); }
  else start();
  window.__molinkGlobe = { arcs: function () { return arcs.length; }, t: function () { return t; }, yaw: function () { return viewYaw(); }, tilt: function () { return viewTilt(); }, pick: function (x, y) { return pick({ clientX: x, clientY: y }); } };
})();
