/* moLink site interactions: scroll reveal, progress bar, cursor glow,
   spotlight cards, hero screenshot parallax, screenshot tabs. */
(function () {
  'use strict';
  const reduced = window.matchMedia('(prefers-reduced-motion: reduce)').matches;

  /* ---------- scroll reveal ---------- */
  const revealEls = document.querySelectorAll('.reveal');
  if ('IntersectionObserver' in window && !reduced) {
    const io = new IntersectionObserver((entries) => {
      entries.forEach((en) => {
        if (en.isIntersecting) { en.target.classList.add('in'); io.unobserve(en.target); }
      });
    }, { threshold: 0.12, rootMargin: '0px 0px -8% 0px' });
    revealEls.forEach((el) => io.observe(el));
  } else {
    revealEls.forEach((el) => el.classList.add('in'));
  }

  /* ---------- nav + progress ---------- */
  const nav = document.querySelector('.nav');
  const progress = document.getElementById('progress');
  function onScroll() {
    const y = window.scrollY || 0;
    if (nav) nav.classList.toggle('scrolled', y > 24);
    if (progress) {
      const max = document.documentElement.scrollHeight - window.innerHeight;
      progress.style.width = (max > 0 ? Math.min(100, (y / max) * 100) : 0) + '%';
    }
  }
  window.addEventListener('scroll', onScroll, { passive: true });
  onScroll();

  /* ---------- cursor glow ---------- */
  const glow = document.getElementById('cursor-glow');
  if (glow && !reduced && window.matchMedia('(hover: hover) and (pointer: fine)').matches) {
    let gx = window.innerWidth / 2, gy = window.innerHeight / 2, tx = gx, ty = gy, on = false;
    window.addEventListener('pointermove', (e) => {
      tx = e.clientX; ty = e.clientY;
      if (!on) { on = true; glow.classList.add('on'); }
    });
    (function loop() {
      gx += (tx - gx) * 0.12; gy += (ty - gy) * 0.12;
      glow.style.transform = 'translate3d(' + gx + 'px,' + gy + 'px,0)';
      requestAnimationFrame(loop);
    })();
  }

  /* ---------- card spotlight ---------- */
  document.querySelectorAll('.card').forEach((card) => {
    card.addEventListener('pointermove', (e) => {
      const r = card.getBoundingClientRect();
      card.style.setProperty('--mx', ((e.clientX - r.left) / r.width * 100) + '%');
      card.style.setProperty('--my', ((e.clientY - r.top) / r.height * 100) + '%');
    });
  });

  /* ---------- hero screenshot 3D tilt ---------- */
  const shot = document.getElementById('hero-shot');
  const hero = document.getElementById('hero');
  if (shot && hero && !reduced) {
    const fine = window.matchMedia('(hover: hover) and (pointer: fine)').matches;
    if (fine) {
      let rx = 0, ry = 0, trx = 0, tryy = 0;
      hero.addEventListener('pointermove', (e) => {
        const r = hero.getBoundingClientRect();
        const px = (e.clientX - r.left) / r.width - 0.5;
        const py = (e.clientY - r.top) / r.height - 0.5;
        trx = -py * 10; tryy = px * 14;
      });
      hero.addEventListener('pointerleave', () => { trx = 0; tryy = 0; });
      (function tilt() {
        rx += (trx - rx) * 0.08; ry += (tryy - ry) * 0.08;
        shot.style.transform = 'rotateY(' + (-12 + ry) + 'deg) rotateX(' + (5 + rx) + 'deg) rotateZ(1deg) translateZ(0)';
        requestAnimationFrame(tilt);
      })();
    }
  }

  /* ---------- screenshot tabs + light/dark shots ---------- */
  const tabs = document.querySelectorAll('.shot-tabs .tab');
  const slides = document.querySelectorAll('.shot-stage .slide');
  tabs.forEach((tab, i) => {
    tab.addEventListener('click', () => {
      tabs.forEach((t) => { t.classList.remove('is-on'); t.setAttribute('aria-selected', 'false'); });
      slides.forEach((s) => s.classList.remove('is-on'));
      tab.classList.add('is-on'); tab.setAttribute('aria-selected', 'true');
      if (slides[i]) slides[i].classList.add('is-on');
    });
  });
  const themeTabs = document.querySelectorAll('.shot-theme .theme-tab');
  function applyShotTheme(theme) {
    themeTabs.forEach((t) => {
      const on = t.dataset.shotTheme === theme;
      t.classList.toggle('is-on', on);
      t.setAttribute('aria-selected', on ? 'true' : 'false');
    });
    slides.forEach((s) => {
      const img = s.querySelector('img');
      if (!img) return;
      const next = theme === 'dark' && img.dataset.dark ? img.dataset.dark : img.dataset.light;
      if (next && img.getAttribute('src') !== next) img.setAttribute('src', next);
    });
    try { localStorage.setItem('molink.site.shotTheme', theme); } catch (e) {}
  }
  themeTabs.forEach((t) => t.addEventListener('click', () => applyShotTheme(t.dataset.shotTheme)));
  let savedShotTheme = 'light';
  try { savedShotTheme = localStorage.getItem('molink.site.shotTheme') || 'light'; } catch (e) {}
  if (savedShotTheme === 'dark') applyShotTheme('dark');

  /* ---------- scene cards: subtle tilt ---------- */
  if (!reduced && window.matchMedia('(hover: hover) and (pointer: fine)').matches) {
    document.querySelectorAll('.scene').forEach((sc) => {
      sc.addEventListener('pointermove', (e) => {
        const r = sc.getBoundingClientRect();
        const px = (e.clientX - r.left) / r.width - 0.5;
        const py = (e.clientY - r.top) / r.height - 0.5;
        sc.style.transform = 'translateY(-5px) perspective(900px) rotateX(' + (-py * 4) + 'deg) rotateY(' + (px * 5) + 'deg)';
      });
      sc.addEventListener('pointerleave', () => { sc.style.transform = ''; });
    });
  }
})();
