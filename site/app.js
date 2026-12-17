(function () {
  var THEME_KEY = 'adder-theme';
  var ACCENT_KEY = 'adder-accent-idx';
  var NAME_PREFIX = 'ADDER_STATE:';
  var root = document.documentElement;

  var CYCLE = [
    { id: 'tyrian',  name: 'Tyrian Red',    hex: '#66023C', hover: '#4d012d', darkInk: '#e06ca9', onSolid: '#ffffff', softLight: 'rgba(102,2,60,0.08)',  softDark: 'rgba(102,2,60,0.34)' },
    { id: 'persian', name: 'Persian Green', hex: '#1B998B', hover: '#147a6f', darkInk: '#47cbbd', onSolid: '#ffffff', softLight: 'rgba(27,153,139,0.11)', softDark: 'rgba(27,153,139,0.26)' },
    { id: 'liberty', name: 'Liberty',       hex: '#53599A', hover: '#3f457d', darkInk: '#8f96db', onSolid: '#ffffff', softLight: 'rgba(83,89,154,0.11)',  softDark: 'rgba(83,89,154,0.30)' }
  ];

  function readHashState() {
    var out = { theme: null, accentIdx: null };
    try {
      var h = (window.location.hash || '').replace(/^#/, '');
      if (!h) return out;
      h.split('&').forEach(function (pair) {
        var kv = pair.split('=');
        if (kv[0] === 't' && (kv[1] === 'light' || kv[1] === 'dark')) out.theme = kv[1];
        if (kv[0] === 'c' && !isNaN(parseInt(kv[1], 10))) out.accentIdx = parseInt(kv[1], 10);
      });
    } catch (e) {}
    return out;
  }

  function readState() {
    var state = readHashState();
    try {
      if ((state.theme === null || state.accentIdx === null) && window.name && window.name.indexOf(NAME_PREFIX) === 0) {
        var parsed = JSON.parse(window.name.slice(NAME_PREFIX.length));
        if (parsed && typeof parsed === 'object') {
          if (state.theme === null && (parsed.theme === 'light' || parsed.theme === 'dark')) state.theme = parsed.theme;
          if (state.accentIdx === null && typeof parsed.accentIdx === 'number') state.accentIdx = parsed.accentIdx;
        }
      }
    } catch (e) {}
    try {
      if (state.theme === null) {
        var lt = localStorage.getItem(THEME_KEY);
        if (lt === 'light' || lt === 'dark') state.theme = lt;
      }
      if (state.accentIdx === null) {
        var lc = localStorage.getItem(ACCENT_KEY);
        if (lc !== null && !isNaN(parseInt(lc, 10))) state.accentIdx = parseInt(lc, 10);
      }
    } catch (e) {}
    return state;
  }

  function saveState(theme, accentIdx) {
    try {
      window.name = NAME_PREFIX + JSON.stringify({ theme: theme, accentIdx: accentIdx });
    } catch (e) {}
    try {
      localStorage.setItem(THEME_KEY, theme);
      localStorage.setItem(ACCENT_KEY, String(accentIdx));
    } catch (e) {}
  }

  function syncInternalLinks(theme, accentIdx) {
    var suffix = '#t=' + theme + '&c=' + accentIdx;
    document.querySelectorAll('a[href]').forEach(function (a) {
      var raw = a.getAttribute('href');
      if (!raw || raw.indexOf('http') === 0 || raw.indexOf('mailto:') === 0 || raw.indexOf('#') === 0) return;
      var base = raw.split('#')[0];
      if (/\.html$/i.test(base)) {
        a.setAttribute('href', base + suffix);
      }
    });
  }

  function applyAccent(idx, theme) {
    var p = CYCLE[((idx % CYCLE.length) + CYCLE.length) % CYCLE.length];
    var isDark = theme === 'dark';
    root.style.setProperty('--tyrian', p.hex);
    root.style.setProperty('--tyrian-hover', p.hover);
    root.style.setProperty('--tyrian-ink', isDark ? p.darkInk : p.hex);
    root.style.setProperty('--tyrian-soft', isDark ? p.softDark : p.softLight);
    root.style.setProperty('--tyrian-on-solid', p.onSolid);
    root.style.setProperty('--tyrian-code-bg', 'rgba(255,255,255,0.16)');
    root.style.setProperty('--tyrian-code-border', 'rgba(255,255,255,0.34)');
    root.setAttribute('data-accent', p.id);
  }

  function applyTheme(theme) {
    root.setAttribute('data-theme', theme);
    var btn = document.getElementById('theme-toggle');
    if (btn) {
      btn.setAttribute('aria-label', theme === 'dark' ? 'Switch to Light theme' : 'Switch to Dark theme');
      btn.setAttribute('title', (theme === 'dark' ? 'Light mode' : 'Dark mode') + ' (cycles Tyrian / Persian / Liberty)');
    }
  }

  var initial = readState();
  var currentTheme = initial.theme || 'light';
  var currentIdx = (typeof initial.accentIdx === 'number') ? initial.accentIdx : 0;
  applyTheme(currentTheme);
  applyAccent(currentIdx, currentTheme);
  saveState(currentTheme, currentIdx);

  document.addEventListener('DOMContentLoaded', function () {
    applyTheme(currentTheme);
    applyAccent(currentIdx, currentTheme);
    syncInternalLinks(currentTheme, currentIdx);

    var controls = document.createElement('div');
    controls.className = 'floating-controls';
    controls.innerHTML =
      '<button id="theme-toggle" class="ctrl-btn" type="button" aria-label="Toggle color theme" title="Toggle Light / Dark (cycles Tyrian / Persian / Liberty)">' +
      '  <svg class="icon-moon" viewBox="0 0 24 24" aria-hidden="true"><path d="M21 12.79A9 9 0 1 1 11.21 3 7 7 0 0 0 21 12.79z"/></svg>' +
      '  <svg class="icon-sun" viewBox="0 0 24 24" aria-hidden="true"><circle cx="12" cy="12" r="5"/><line x1="12" y1="1" x2="12" y2="3"/><line x1="12" y1="21" x2="12" y2="23"/><line x1="4.22" y1="4.22" x2="5.64" y2="5.64"/><line x1="18.36" y1="18.36" x2="19.78" y2="19.78"/><line x1="1" y1="12" x2="3" y2="12"/><line x1="21" y1="12" x2="23" y2="12"/><line x1="4.22" y1="19.78" x2="5.64" y2="18.36"/><line x1="18.36" y1="5.64" x2="19.78" y2="4.22"/></svg>' +
      '</button>';

    document.body.appendChild(controls);

    document.getElementById('theme-toggle').addEventListener('click', function () {
      currentTheme = root.getAttribute('data-theme') === 'dark' ? 'light' : 'dark';
      currentIdx = (currentIdx + 1) % CYCLE.length;
      applyTheme(currentTheme);
      applyAccent(currentIdx, currentTheme);
      saveState(currentTheme, currentIdx);
      syncInternalLinks(currentTheme, currentIdx);
    });

    document.querySelectorAll('.copy-btn').forEach(function (btn) {
      btn.addEventListener('click', function () {
        var target = document.getElementById(btn.getAttribute('data-copy'));
        if (!target || !navigator.clipboard) return;
        navigator.clipboard.writeText(target.innerText).then(function () {
          var prev = btn.textContent;
          btn.textContent = 'Copied';
          setTimeout(function () {
            btn.textContent = prev;
          }, 1400);
        });
      });
    });

    // Telemetry Carousel (auto-slide, pauses on manual interaction) + Click-to-Enlarge Lightbox
    var carousel = document.getElementById('bench-carousel');
    if (carousel) {
      var slides = carousel.querySelectorAll('.carousel-slide');
      var dots = carousel.querySelectorAll('.carousel-dot');
      var titleEl = carousel.querySelector('.carousel-title');
      var prevBtn = carousel.querySelector('[data-dir="prev"]');
      var nextBtn = carousel.querySelector('[data-dir="next"]');
      var idx = 0;
      var timer = null;
      var paused = false;

      function showSlide(n) {
        idx = ((n % slides.length) + slides.length) % slides.length;
        slides.forEach(function (s, i) { s.classList.toggle('active', i === idx); });
        dots.forEach(function (d, i) { d.classList.toggle('active', i === idx); });
        if (titleEl && slides[idx]) {
          titleEl.textContent = slides[idx].getAttribute('data-title') || '';
        }
      }

      function pauseAuto() {
        if (!paused) {
          paused = true;
          if (timer) { clearInterval(timer); timer = null; }
        }
      }

      if (prevBtn) prevBtn.addEventListener('click', function () { pauseAuto(); showSlide(idx - 1); });
      if (nextBtn) nextBtn.addEventListener('click', function () { pauseAuto(); showSlide(idx + 1); });
      dots.forEach(function (d, i) {
        d.addEventListener('click', function () { pauseAuto(); showSlide(i); });
      });

      showSlide(0);
      timer = setInterval(function () { showSlide(idx + 1); }, 5000);

      var lightbox = document.createElement('div');
      lightbox.className = 'lightbox';
      lightbox.innerHTML = '<img alt="Enlarged benchmark figure" />';
      document.body.appendChild(lightbox);
      var lbImg = lightbox.querySelector('img');

      carousel.querySelectorAll('.figure-img').forEach(function (img) {
        img.addEventListener('click', function () {
          pauseAuto();
          lbImg.src = img.src;
          lbImg.alt = img.alt;
          lightbox.classList.add('open');
        });
      });

      lightbox.addEventListener('click', function () { lightbox.classList.remove('open'); });
      document.addEventListener('keydown', function (e) {
        if (e.key === 'Escape') lightbox.classList.remove('open');
      });
    }
  });
})();
