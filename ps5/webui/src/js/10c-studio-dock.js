  // ---------- Machete Studio Pro: Creative Dock & Presets ----------
  function fireEvent(el, type) {
    if (!el || !el.dispatchEvent) return;
    try {
      if (typeof Event === 'function') {
        el.dispatchEvent(new Event(type));
        return;
      }
    } catch (e) {}
    try {
      if (document.createEvent) {
        var ev = document.createEvent('HTMLEvents');
        ev.initEvent(type, true, true);
        el.dispatchEvent(ev);
      }
    } catch (e) {}
  }

  var STYLE_PRESETS = {
    cinematic: ', cinematic lighting, 8k resolution, photorealistic, dramatic atmosphere, octane render, unreal engine 5, ray tracing',
    photo: ', professional 35mm photograph, soft natural lighting, high dynamic range, f/1.8, bokeh, hyper-detailed skin texture',
    cyberpunk: ', cyberpunk neon aesthetic, volumetric fog, rainy reflections, intricate mechanical details, vibrant glowing palette',
    anime: ', anime visual masterpiece, makoto shinkai aesthetic, luminous color grading, clean linework, atmospheric depth',
    product: ', commercial studio product photography, pristine clean background, balanced softbox illumination, sharp focus, 8k',
    fantasy: ', dark fantasy epic composition, ethereal bioluminescent glow, ornate medieval architecture, mythical atmosphere',
    retro: ', 90s vintage film photography, 35mm grain, nostalgic warm hues, disposable camera aesthetic, authentic color grading',
    concept: ', digital concept art, matte painting, trending on artstation, masterpiece, intricate composition, cinematic vista'
  };

  function cleanPromptCommas(str) {
    return String(str || '').replace(/,\s*,+/g, ', ').replace(/^[,\s]+|[,\s]+$/g, '');
  }

  function syncAspectButtons(w, h) {
    var aspectBtns = document.querySelectorAll('.aspect-btn');
    for (var i = 0; i < aspectBtns.length; i++) {
      var bw = parseInt(aspectBtns[i].getAttribute('data-w'), 10);
      var bh = parseInt(aspectBtns[i].getAttribute('data-h'), 10);
      if (bw === w && bh === h) {
        aspectBtns[i].classList.add('on');
      } else {
        aspectBtns[i].classList.remove('on');
      }
    }
  }
  window.syncAspectGrid = function () {
    syncAspectButtons(parseInt($('w').value, 10), parseInt($('h').value, 10));
  };

  function initStudioDock() {
    // Style chips
    var chips = document.querySelectorAll('.style-chip');
    function syncStyleChips() {
      var curLow = ($('prompt') ? $('prompt').value : '').toLowerCase();
      for (var ci = 0; ci < chips.length; ci++) {
        var sk = chips[ci].getAttribute('data-style');
        var stxt = STYLE_PRESETS[sk] ? STYLE_PRESETS[sk].replace(/^,\s*/, '').toLowerCase() : '';
        if (stxt && curLow.indexOf(stxt) !== -1) {
          chips[ci].classList.add('on');
        } else {
          chips[ci].classList.remove('on');
        }
      }
    }
    for (var i = 0; i < chips.length; i++) {
      (function (btn) {
        btn.onclick = function () {
          var key = btn.getAttribute('data-style');
          var raw = STYLE_PRESETS[key];
          if (!raw) return;
          var core = raw.replace(/^,\s*/, '').trim();
          var p = $('prompt');
          var idx = p.value.toLowerCase().indexOf(core.toLowerCase());
          if (idx === -1) {
            var base = cleanPromptCommas(p.value);
            p.value = base ? (base + ', ' + core) : core;
            btn.classList.add('on');
          } else {
            p.value = cleanPromptCommas(p.value.slice(0, idx) + p.value.slice(idx + core.length));
            btn.classList.remove('on');
          }
          fireEvent(p, 'input');
          persist();
        };
      })(chips[i]);
    }

    // Magic polish button
    var magicBtn = $('magic-polish');
    if (magicBtn) {
      magicBtn.onclick = function () {
        var p = $('prompt');
        var corePolish = 'ultra-detailed masterpiece, cinematic illumination, hyper-realistic textures, 8k octane render';
        var cur = p.value || '';
        var tokens = corePolish.split(',');
        var toAdd = [];
        for (var ti = 0; ti < tokens.length; ti++) {
          var tk = tokens[ti].trim();
          if (cur.toLowerCase().indexOf(tk.toLowerCase()) === -1) {
            toAdd.push(tk);
          }
        }
        if (toAdd.length) {
          var base = cleanPromptCommas(cur);
          p.value = base ? (base + ', ' + toAdd.join(', ')) : toAdd.join(', ');
          toast('Prompt polished with quality descriptors.');
          fireEvent(p, 'input');
          persist();
        } else {
          toast('Prompt already enhanced.');
        }
      };
    }

    // Prompt clear button
    var clrBtn = $('prompt-clear');
    var promptEl = $('prompt');
    function updateClearBtn() {
      if (clrBtn && promptEl) {
        clrBtn.style.display = promptEl.value.trim().length > 0 ? 'inline-block' : 'none';
      }
      syncStyleChips();
    }
    if (promptEl) {
      promptEl.addEventListener('input', updateClearBtn);
      updateClearBtn();
    }
    if (clrBtn && promptEl) {
      clrBtn.onclick = function () {
        promptEl.value = '';
        updateClearBtn();
        // remove active state from style chips
        var chips = document.querySelectorAll('.style-chip');
        for (var c = 0; c < chips.length; c++) chips[c].classList.remove('on');
        fireEvent(promptEl, 'input');
        persist();
      };
    }

    // Quick negative chips
    var negChips = document.querySelectorAll('.neg-chip');
    for (var n = 0; n < negChips.length; n++) {
      (function (nBtn) {
        nBtn.onclick = function () {
          var negText = nBtn.getAttribute('data-neg');
          if (!negText) return;
          var negField = $('neg');
          if (negField.value.indexOf(negText.trim()) === -1) {
            negField.value = negField.value ? (negField.value.trim().replace(/,+$/, '') + ', ' + negText) : negText;
            nBtn.classList.add('on');
          } else {
            negField.value = negField.value.replace(negText, '').replace(negText.trim(), '').replace(/,\s*,/g, ',').replace(/^,\s*|,\s*$/g, '');
            nBtn.classList.remove('on');
          }
          fireEvent(negField, 'input');
          persist();
        };
      })(negChips[n]);
    }

    // Aspect ratio buttons
    var aspectBtns = document.querySelectorAll('.aspect-btn');
    for (var j = 0; j < aspectBtns.length; j++) {
      (function (btn) {
        btn.onclick = function () {
          var w = parseInt(btn.getAttribute('data-w'), 10);
          var h = parseInt(btn.getAttribute('data-h'), 10);
          if (w && h) {
            $('w').value = w;
            $('h').value = h;
            syncAspectButtons(w, h);
            markPreset();
            persist();
            fireEvent($('w'), 'change');
          }
        };
      })(aspectBtns[j]);
    }

    // Watch for size inputs to sync aspect buttons
    var wInput = $('w');
    var hInput = $('h');
    if (wInput && hInput) {
      var syncAspectFromInputs = function () {
        syncAspectButtons(parseInt(wInput.value, 10), parseInt(hInput.value, 10));
      };
      wInput.addEventListener('change', syncAspectFromInputs);
      hInput.addEventListener('change', syncAspectFromInputs);
      syncAspectFromInputs();
    }

    // Face Studio Scenario Presets
    var faceChips = document.querySelectorAll('.face-preset-chip');
    for (var f = 0; f < faceChips.length; f++) {
      (function (fBtn) {
        fBtn.onclick = function () {
          var scenarioPrompt = fBtn.getAttribute('data-prompt');
          if (!scenarioPrompt) return;
          var p = $('prompt');
          var base = p.value || '';
          for (var j = 0; j < faceChips.length; j++) {
            var sp = faceChips[j].getAttribute('data-prompt');
            if (sp) {
              var idx = base.indexOf(sp);
              if (idx !== -1) base = base.slice(0, idx) + base.slice(idx + sp.length);
            }
          }
          base = cleanPromptCommas(base.replace(/A close-up portrait of a person/gi, ''));
          p.value = base ? (base + ', ' + scenarioPrompt) : ('A close-up portrait of a person ' + scenarioPrompt);
          var enBox = $('facestudio-enable');
          if (enBox && !enBox.checked) {
            enBox.checked = true;
            toggleFaceStudio();
          }
          toast('Scenario applied. Face lock engaged.');
          fireEvent(p, 'input');
          persist();
        };
      })(faceChips[f]);
    }
  }
