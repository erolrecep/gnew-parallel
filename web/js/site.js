/* GNew Parallel Docs Portal — Minimal Vanilla JS (zero dependencies) */
(function () {
  "use strict";

  /* 1. Copy-to-clipboard buttons on every <pre> block */
  document.querySelectorAll("pre").forEach(function (pre) {
    var wrap = pre.parentElement;
    if (!wrap || !wrap.classList.contains("code-wrap")) {
      wrap = document.createElement("div");
      wrap.className = "code-wrap";
      pre.parentNode.insertBefore(wrap, pre);
      wrap.appendChild(pre);
    }
    var btn = document.createElement("button");
    btn.type = "button";
    btn.className = "copy-btn";
    btn.textContent = "Copy";
    btn.addEventListener("click", function () {
      var text = pre.innerText;
      if (navigator.clipboard && navigator.clipboard.writeText) {
        navigator.clipboard.writeText(text).then(function () {
          btn.textContent = "Copied!";
          btn.classList.add("copied");
          setTimeout(function () {
            btn.textContent = "Copy";
            btn.classList.remove("copied");
          }, 1400);
        });
      }
    });
    wrap.appendChild(btn);
  });

  /* 2. Declarative tab switcher ([data-tabs]) */
  document.querySelectorAll("[data-tabs]").forEach(function (group) {
    var buttons = group.querySelectorAll("[data-tab]");
    var panels = group.querySelectorAll("[data-panel]");
    buttons.forEach(function (btn) {
      btn.addEventListener("click", function () {
        var target = btn.getAttribute("data-tab");
        buttons.forEach(function (b) {
          b.classList.toggle("active", b === btn);
        });
        panels.forEach(function (p) {
          p.classList.toggle("active", p.getAttribute("data-panel") === target);
        });
      });
    });
  });

  /* 3. Benchmark table category filter ([data-filter-group]) */
  document.querySelectorAll("[data-filter-group]").forEach(function (bar) {
    var targetId = bar.getAttribute("data-filter-group");
    var container = document.getElementById(targetId);
    if (!container) return;
    var buttons = bar.querySelectorAll("[data-filter]");
    buttons.forEach(function (btn) {
      btn.addEventListener("click", function () {
        var filter = btn.getAttribute("data-filter");
        buttons.forEach(function (b) {
          b.classList.toggle("active", b === btn);
        });
        container.querySelectorAll("[data-category]").forEach(function (row) {
          var cat = row.getAttribute("data-category");
          row.style.display = filter === "all" || cat === filter ? "" : "none";
        });
      });
    });
  });

  /* 4. Live search filter ([data-search-target]) */
  document.querySelectorAll("[data-search-target]").forEach(function (input) {
    var targetId = input.getAttribute("data-search-target");
    var target = document.getElementById(targetId);
    if (!target) return;
    input.addEventListener("input", function () {
      var q = input.value.trim().toLowerCase();
      target.querySelectorAll("[data-searchable]").forEach(function (el) {
        var text = el.textContent.toLowerCase();
        el.style.display = !q || text.indexOf(q) !== -1 ? "" : "none";
      });
    });
  });
})();
