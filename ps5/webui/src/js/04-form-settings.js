  // ---------- form <-> settings ----------
  function getForm() {
    return {
      w: size8('w', 512), h: size8('h', 512),
      steps: Math.round(num('steps', 20, 1, 150)), cfg: num('cfg', 7, 0, 30),
      sampler: $('sampler').value, scheduler: $('scheduler').value,
      clip: clipSkipShown() ? clipValue() : -1,
      shift: parseFloat($('shift').value) > 0 ? Math.min(20, parseFloat($('shift').value)) : 0,
      seed: parseInt($('seed').value, 10),
      loras: loraSel.slice(),
      hr: {
        on: $('hr-on').checked, up: $('hr-up').value || 'Latent',
        scale: num('hr-scale', 1.5, 1, 4), steps: Math.round(num('hr-steps', 0, 0, 150)), den: num('hr-den', 0.5, 0.05, 1)
      }
    };
  }

  // The hires fix's fields; h is a form's hr ({on, up, scale, steps, den}) or nothing (off).
  function setHires(h) {
    h = h || {};
    $('hr-on').checked = !!h.on;
    if (h.up) setSelect('hr-up', h.up, 'Latent');
    $('hr-scale').value = h.scale || 1.5;
    $('hr-steps').value = h.steps || 0;
    $('hr-den').value = h.den || 0.5;
    drawHires();
  }

  function hiresSize() {
    var f = getForm();
    return { w: Math.round(f.w * f.hr.scale / 8) * 8, h: Math.round(f.h * f.hr.scale / 8) * 8 };
  }

  function drawHires() {
    var on = $('hr-on').checked;
    show('hr-box', on);
    if (!on) return;
    var t = hiresSize(), big = Math.max(t.w, t.h);
    // At ×1 the second pass keeps the size: it only redoes the details.
    if (num('hr-scale', 1.5, 1, 4) === 1) {
      text($('hr-hint'), 'A second pass at the same size (' + t.w + '×' + t.h + '): it refines the details without making the image larger. ' +
        'A denoising strength of 0.3 to 0.4 keeps the picture as it is.');
      return;
    }
    text($('hr-hint'), 'The image comes out at about ' + t.w + '×' + t.h + '. ' +
      (big > 4096 ? 'That is larger than the server allows (4096).'
        : big > 2048 ? 'Over 2048 px is not measured on the console.'
          : 'A latent upscaler is quickest; a model (ESRGAN) keeps more detail. Strength 0.3 to 0.6 keeps the picture and adds detail.'));
  }

  function setSelect(id, value, fallback) {
    var sel = $(id);
    for (var i = 0; i < sel.options.length; i++) {
      if (sel.options[i].value === value) { sel.value = value; return; }
    }
    sel.value = fallback || 'default';
  }

  function setForm(o) {
    if (o.w) $('w').value = o.w;
    if (o.h) $('h').value = o.h;
    if (o.steps) $('steps').value = o.steps;
    if (o.cfg !== undefined && o.cfg !== null) $('cfg').value = o.cfg;
    setSelect('sampler', o.sampler || 'default');
    setSelect('scheduler', o.scheduler || 'default');
    $('clipskip').value = o.clip > 0 ? o.clip : '';
    $('shift').value = o.shift > 0 ? o.shift : '';
    if (o.seed !== undefined && o.seed !== null && !isNaN(o.seed)) $('seed').value = o.seed;
    loraSel = [];
    var ls = o.loras && o.loras.length ? o.loras : [];
    for (var i = 0; i < ls.length; i++) {
      if (ls[i] && typeof ls[i].path === 'string') loraSel.push({ path: ls[i].path, m: Number(ls[i].m) || 0 });
    }
    drawLoraPicker();
    if (typeof syncAspectGrid === 'function') syncAspectGrid();
    setHires(o.hr);
    markPreset();
    summary();
  }

  // The preset's prompt starters ("# prompt:", "# negative:"): the server puts them before the prompts
  // of every run while the preset is loaded, so they are shown, not added to the fields.
  function drawStarters(entry) {
    var p = entry && entry.prompt ? entry.prompt : '', n = entry && entry.negative ? entry.negative : '';
    text($('starter'), p ? 'The preset puts this before the prompt: ' + p : '');
    show('starter', !!p);
    text($('negstarter'), n ? 'The preset puts this before the negative prompt: ' + n : '');
    show('negstarter', !!n);
  }

  // CLIP skip is a setting of the models that read the prompt with CLIP: SD 1.5, SD 2.1 and SDXL (and of
  // models the page cannot tell). Auto is sd.cpp's: 1 for SD 1.5, 2 for the others. 1 only for SD 1.5:
  // with it an SDXL model makes noise, so the server ignores a 1 there.
  function clipSkipShown() { return $('cliprow').style.display !== 'none'; }

  // The CLIP skip field: a whole number from 1 to 12, or -1 for Auto (empty).
  function clipValue() {
    var v = parseInt($('clipskip').value, 10);
    return v >= 1 && v <= 12 ? v : -1;
  }

  // - and + from Auto start at what Auto is for the model (1 for SD 1.5, else 2); under 1 is Auto again.
  function clipStep(d) {
    var v = clipValue();
    if (v < 0) v = st.clipAuto || 2;
    v += d;
    $('clipskip').value = v < 1 ? '' : Math.min(12, v);
    persist();
  }

  // a number past 12 is 12; nothing, 0 or text is Auto
  function clipTyped() {
    var n = parseInt($('clipskip').value, 10);
    $('clipskip').value = n > 12 ? 12 : n >= 1 ? n : '';
    persist();
  }

  function drawClipSkip(entry) {
    var fam = entry ? familyOf(entry, entry.base ? findModel(entry.base) : null) : '';
    var sd1 = fam === 'SD 1.5', on = fam === '' || sd1 || fam === 'SD 2.1' || fam === 'SDXL';
    $('cliprow').style.display = on ? '' : 'none';
    show('cliphint', on);
    st.clipAuto = sd1 ? 1 : 2;
    $('clipskip').placeholder = sd1 ? 'Auto (1)' : fam ? 'Auto (2)' : 'Auto';
    text($('cliphint-t'), sd1 ? 'Empty is Auto, 1 for SD 1.5; some anime models want 2.'
      : fam === 'SDXL' ? 'Empty is Auto, 2 for SDXL (Pony and Illustrious too). A 1 counts as Auto here: it makes noise on SDXL.'
      : fam ? 'Empty is Auto, 2 for ' + fam + '. A 1 counts as Auto for it.'
      : 'Empty is Auto: 1 for SD 1.5, 2 for SDXL.');
  }

  function persist() {
    growPrompt();
    save('prompt', $('prompt').value);
    save('neg', $('neg').value);
    save('set.' + (st.mkey || '_'), JSON.stringify(getForm()));
    summary();
  }

  // The one-line summary on each settings group's row (the group is open or shut).
  function summary() {
    var seed = parseInt($('seed').value, 10);
    var steps = Math.round(num('steps', 20, 1, 150));
    var scale = num('hr-scale', 1.5, 1, 4);
    text($('grp-size-s'), parseInt($('w').value, 10) + '×' + parseInt($('h').value, 10));
    text($('grp-quality-s'), steps + (steps === 1 ? ' step' : ' steps') + ' · CFG ' + num('cfg', 7, 0, 30) +
      ($('sampler').value !== 'default' ? ' · ' + $('sampler').value : '') +
      (clipSkipShown() && clipValue() > 0 ? ' · CLIP skip ' + clipValue() : ''));
    text($('grp-style-s'), loraSel.length ? loraSel.length + (loraSel.length === 1 ? ' LoRA' : ' LoRAs') : 'none');
    text($('hr-sect-s'), !$('hr-on').checked ? 'off' : scale === 1 ? 'refine pass' : '×' + scale);
    text($('grp-seed-s'), isNaN(seed) || seed < 0 ? 'random' : String(seed));
    text($('vid-sect-s'), parseInt($('frames').value, 10) + ' frames · ' + parseInt($('fps').value, 10) + ' fps' +
      (parseFloat($('shift').value) > 0 ? ' · shift ' + parseFloat($('shift').value) : ''));
    drawHires();
    if ($('ps-box').style.display !== 'none') drawSaveBox();
  }

  // The form follows the loaded model. After the user pressed Use (st.announce) it gets the
  // model's defaults, seed kept; on a passive load (reload, another client switched) the
  // settings saved for that model come back, else its defaults. The key is the library id
  // (two presets can share a file).
  function applyModel(name, entry) {
    var key = entry ? entry.id : (name || '');
    var changed = key !== st.mkey;
    st.model = name;
    st.mkey = key;
    st.mid = entry ? entry.id : '';
    st.preset = presetFor(name, entry);
    text($('presetnote'), presetNote(st.preset));
    st.cnModel = entry && entry.control_net ? entry.control_net : '';
    drawStarters(entry);
    drawClipSkip(entry);
    drawVideoStart();
    drawGuide();
    drawMode();
    if (!changed) return;
    var saved = null;
    try { saved = JSON.parse(load('set.' + (key || '_'))); } catch (e) {}
    var keep = parseInt($('seed').value, 10);
    if (st.announce) saved = null;
    var form = saved || st.preset;
    setForm(form);
    if (!saved && entry && entry.default_lora && (!form || !form.loras || !form.loras.length) &&
        typeof loraList !== 'undefined' && loraList && loraList.length) {
      var wantName = entry.default_lora.split('/').pop();
      for (var li = 0; li < loraList.length; li++) {
        var curPath = loraList[li].path || '';
        if (curPath === entry.default_lora || curPath.split('/').pop() === wantName) {
          loraSel = [{ path: curPath, m: 1.0, off: false }];
          drawLoraPicker();
          break;
        }
      }
    }
    if (!saved && !isNaN(keep)) $('seed').value = keep;
    summary();
    if (st.announce) {
      var p = st.preset;
      toast(st.announce + ' is ready. ' + (
        'Its defaults are set: ' + p.w + '×' + p.h + ', ' + p.steps + (p.steps === 1 ? ' step' : ' steps') + ', CFG ' + p.cfg + '.'));
    }
    st.announce = '';
  }

  function toggleTurboMode() {
    var btn = $('btn-turbo');
    if (!btn) return;
    var active = btn.classList.contains('active');
    var isVideo = !!st.video || /wan|video|ltx/i.test($('cm-name').textContent || '');
    var fam = typeof loadedFamily === 'function' ? loadedFamily() : '';
    if (active) {
      btn.classList.remove('active');
      if (btn._turboWas) {
        $('steps').value = btn._turboWas.steps;
        $('cfg').value = btn._turboWas.cfg;
        if (btn._turboWas.sampler) setSelect('sampler', btn._turboWas.sampler);
        if (btn._turboWas.scheduler) setSelect('scheduler', btn._turboWas.scheduler);
      } else {
        $('steps').value = isVideo ? 20 : 25;
        $('cfg').value = isVideo ? 6.0 : 7.0;
      }
      if (btn._turboLoraPath) {
        for (var r = loraSel.length - 1; r >= 0; r--) {
          if (loraSel[r].path === btn._turboLoraPath) {
            loraSel.splice(r, 1);
          }
        }
        btn._turboLoraPath = '';
        if (typeof drawLoraPicker === 'function') drawLoraPicker();
      }
      btn._turboWas = null;
      persist();
      if (typeof toast === 'function') toast('Turbo mode disabled (previous settings restored).');
    } else {
      btn._turboWas = {
        steps: $('steps').value,
        cfg: $('cfg').value,
        sampler: $('sampler').value,
        scheduler: $('scheduler').value
      };
      btn._turboLoraPath = '';
      var matchedLora = '';
      if (typeof loraList !== 'undefined' && loraList && loraList.length) {
        for (var i = 0; i < loraList.length; i++) {
          var lItem = loraList[i];
          var lp = (lItem.path || '').toLowerCase();
          var isFast = lp.indexOf('causvid') !== -1 || lp.indexOf('lightning') !== -1 ||
            lp.indexOf('turbo') !== -1 || lp.indexOf('dmd2') !== -1 || lp.indexOf('lcm') !== -1;
          var wrongFam = typeof otherFamily === 'function' && otherFamily(lItem.path, lItem.name || '', fam);
          if (isFast && !wrongFam) {
            var already = false;
            for (var j = 0; j < loraSel.length; j++) {
              if (loraSel[j].path === lItem.path) { already = true; loraSel[j].off = false; break; }
            }
            if (!already) {
              loraSel.push({ path: lItem.path, m: 1.0, off: false });
              btn._turboLoraPath = lItem.path;
            }
            matchedLora = lItem.name || lItem.path;
            if (typeof fastLoraSettings === 'function' && fastLoraSettings(lItem.path)) {
              var fs = fastLoraSettings(lItem.path);
              $('steps').value = fs.steps;
              $('cfg').value = fs.cfg;
              if (fs.sampler) setSelect('sampler', fs.sampler);
              if (fs.scheduler) setSelect('scheduler', fs.scheduler);
            } else {
              $('steps').value = isVideo ? 4 : 8;
              $('cfg').value = 1.0;
            }
            if (typeof drawLoraPicker === 'function') drawLoraPicker();
            break;
          }
        }
      }
      if (!matchedLora) {
        $('steps').value = isVideo ? 4 : 8;
        $('cfg').value = 1.0;
      }
      btn.classList.add('active');
      persist();
      if (typeof toast === 'function') {
        if (matchedLora) {
          toast('Turbo mode enabled with LoRA ' + matchedLora + ': ' + $('steps').value + ' steps, CFG ' + $('cfg').value + '.');
        } else {
          toast('Turbo step settings applied (' + $('steps').value + ' steps, CFG ' + $('cfg').value + '; no fast LoRA installed for ' + (fam || 'this model') + ').', 5000);
        }
      }
    }
  }

