(() => {
  const $ = (id) => document.getElementById(id);
  let token = sessionStorage.getItem('clapper_token') || '';
  let lastStatus = null;
  let formHydrated = { wifi: false, time: false, led: false };
  let failCount = 0;

  function showToast(msg, isErr = false) {
    const el = $('toast');
    el.textContent = msg;
    el.className = 'toast ' + (isErr ? 'err' : 'ok');
    el.classList.remove('hidden');
    clearTimeout(el._t);
    el._t = setTimeout(() => el.classList.add('hidden'), 3500);
  }

  function updateAuthButton() {
    $('btnAuth').textContent = token ? 'Admin Signed In' : 'Admin Login';
  }

  function openLoginModal() {
    $('loginPw').value = '';
    $('loginModal').classList.remove('hidden');
    $('loginPw').focus();
  }

  async function api(path, opts = {}) {
    const headers = Object.assign({}, opts.headers || {});
    if (token) headers['Authorization'] = 'Bearer ' + token;
    if (opts.json !== undefined) {
      headers['Content-Type'] = 'application/json';
      opts.body = JSON.stringify(opts.json);
      delete opts.json;
    }
    const res = await fetch(path, Object.assign({}, opts, { headers }));
    let data = {};
    try { data = await res.json(); } catch (_) {}
    if (res.status === 401) {
      token = '';
      sessionStorage.removeItem('clapper_token');
      updateAuthButton();
      openLoginModal();
      throw new Error(data.error || 'Authentication required');
    }
    if (res.status === 423) {
      throw new Error('Blocked by Recording Lock (HTTP 423)');
    }
    if (!res.ok || data.ok === false) {
      throw new Error(data.error || ('HTTP ' + res.status));
    }
    return data;
  }

  function drawMatrix(canvasId, preview) {
    const canvas = $(canvasId);
    if (!canvas || !Array.isArray(preview) || preview.length !== 64) return;
    const ctx = canvas.getContext('2d');
    const w = canvas.width;
    const cell = w / 8;
    ctx.fillStyle = '#080b0e';
    ctx.fillRect(0, 0, w, w);
    for (let i = 0; i < 64; i++) {
      const r = Math.floor(i / 8);
      const c = i % 8;
      const v = preview[i] || 0;
      const red = (v >> 16) & 255;
      const grn = (v >> 8) & 255;
      const blu = v & 255;
      const boost = (x) => x > 0 ? Math.min(255, 45 + x * 3) : 0;
      ctx.fillStyle = (red || grn || blu) ? `rgb(${boost(red)},${boost(grn)},${boost(blu)})` : '#151c24';
      ctx.beginPath();
      ctx.arc(c * cell + cell / 2, r * cell + cell / 2, cell * 0.36, 0, Math.PI * 2);
      ctx.fill();
    }
  }

  function stateBadgeClass(st) {
    if (st === 'SYNCED') return 'badge badge-ok';
    if (st === 'HOLDOVER' || st === 'SYNCING') return 'badge badge-amber';
    return 'badge badge-red';
  }

  function renderStatus(s) {
    lastStatus = s;
    $('connDot').className = 'dot ok';
    $('bannerStale').classList.add('hidden');
    $('hdrDevId').textContent = s.device_id || 'LED-Clapper';

    $('bannerLocked').classList.toggle('hidden', !s.recording_lock);
    const lockBtn = $('btnLockToggle');
    lockBtn.textContent = s.recording_lock ? 'Lock: ON' : 'Lock: OFF';
    lockBtn.classList.toggle('locked', !!s.recording_lock);

    const defMsgs = [];
    if (s.default_admin_pw_in_use) defMsgs.push('default admin password');
    if (s.default_ap_pw_in_use) defMsgs.push('default AP Wi-Fi password');
    $('bannerDefaultPw').classList.toggle('hidden', defMsgs.length === 0);
    $('defaultPwDetail').textContent = defMsgs.join(' and ');

    const t = s.time || {};
    const l = s.led || {};
    const w = s.wifi || {};

    $('dUtcIso').textContent = t.utc_valid ? t.utc_iso : (t.clock_state || 'UNSYNCED');
    $('dClockState').textContent = t.clock_state || '--';
    $('dClockState').className = stateBadgeClass(t.clock_state);
    $('dSlewingBadge').classList.toggle('hidden', !t.slewing);
    $('dSegId').textContent = t.segment_id ?? 0;
    $('dSource').textContent = `${t.source || 'NONE'} / ${t.source_mode || '--'}`;
    $('dUSync').textContent = t.u_sync_us >= 0 ? (t.u_sync_us / 1000).toFixed(2) + ' ms' : '--';
    $('dUDrift').textContent = t.u_drift_us >= 0 ? (t.u_drift_us / 1000).toFixed(2) + ' ms' : '--';
    $('dUTotal').textContent = t.u_total_us >= 0 ? (t.u_total_us / 1000).toFixed(2) + ' ms' : '--';
    $('dHoldover').textContent = `${((t.holdover_elapsed_ms || 0) / 1000).toFixed(1)}s / ${t.holdover_limit_s || '--'}s`;

    $('dLedModeBadge').textContent = l.mode || 'utc';
    $('dPayload').textContent = l.last_code_hex || '--';
    $('dCounter').textContent = l.counter ?? '--';
    $('dRateBright').textContent = `${l.rate_hz || '--'} Hz / ${l.brightness ?? '--'}`;
    $('dCurrent').textContent = `${l.estimated_ma ?? '--'} / ${l.max_current_ma ?? 500} mA`;

    $('dApInfo').textContent = w.ap_active ? `${w.ap_ssid} (${w.ap_ip}, ${w.ap_clients} cli)` : 'Disabled';
    $('dStaInfo').textContent = w.sta_connected ? `${w.sta_ssid} (${w.sta_ip}, ${w.sta_rssi} dBm)` : (w.sta_connecting ? `Connecting ${w.sta_ssid}...` : 'Disconnected');
    $('dNetErr').textContent = w.last_error || 'none';
    $('dLateP99').textContent = `${((l.lateness_p99_us || 0) / 1000).toFixed(2)} ms`;
    $('dLateMax').textContent = `${((l.lateness_max_us || 0) / 1000).toFixed(2)} ms`;
    $('dMissed').textContent = l.missed_slots ?? 0;

    drawMatrix('dashCanvas', l.preview);
    drawMatrix('ledCanvas', l.preview);

    // Time tab telemetry
    const sn = t.sntp || {};
    $('tLastServer').textContent = sn.last_server || '--';
    $('tLastRtt').textContent = sn.last_rtt_us ? (sn.last_rtt_us / 1000).toFixed(2) + ' ms' : '--';
    $('tLastUSync').textContent = sn.last_u_sync_us ? (sn.last_u_sync_us / 1000).toFixed(2) + ' ms' : '--';
    $('tCounts').textContent = `${sn.ok_count || 0} / ${sn.fail_count || 0}`;
    $('tLastCorr').textContent = `${((t.last_correction_us || 0) / 1000).toFixed(2)} ms`;
    $('tLastErr').textContent = sn.last_error || 'none';
    if (sn.syncing) $('syncFeedback').textContent = 'SNTP burst in progress...';

    // LED tab telemetry
    $('lEstMa').textContent = `${l.estimated_ma ?? '--'} / ${l.max_current_ma ?? 500} mA`;
    $('lScaled').textContent = l.power_scaled ? 'YES (budget clamped)' : 'No';
    $('lTxUs').textContent = `${l.last_tx_us ?? '--'} µs (max ${l.max_tx_us ?? '--'} µs)`;
    $('ledTestWarn').classList.toggle('hidden', l.mode === 'utc');

    // System tab
    $('sFw').textContent = `${s.firmware_version} (stage ${s.stage})`;
    $('sDevId').textContent = s.device_id;
    $('sUptime').textContent = `#${s.boot_id} / ${s.uptime_s}s`;
    $('sReset').textContent = s.reset_reason;
    $('sHeap').textContent = `${Math.round((s.free_heap || 0) / 1024)} KB`;
    $('sLate').textContent = `${l.lateness_p50_us}/${l.lateness_p95_us}/${l.lateness_p99_us}/${l.lateness_max_us} µs`;
    $('sFlash').textContent = `${s.last_flash_write_us}/${s.max_flash_write_us} µs (${s.flash_stalls} stalls)`;
    $('sLogsCount').textContent = s.persisted_logs ?? 0;

    if (!formHydrated.time) {
      $('tSourceMode').value = t.source_mode || 'NTP_PREFERRED';
      $('tNtp1').value = t.ntp_server_1 || 'pool.ntp.org';
      $('tNtp2').value = t.ntp_server_2 || 'time.google.com';
      $('tIntS').value = t.ntp_interval_s || 60;
      $('tPpm').value = t.assumed_ppm || 20;
      $('tDriftMs').value = t.holdover_drift_budget_ms || 10;
      $('tMaxUSync').value = t.max_u_sync_ms || 25;
      updateTimeHint();
      formHydrated.time = true;
    }

    if (!formHydrated.led) {
      $('lMode').value = l.mode || 'utc';
      $('lBright').value = l.brightness ?? 16;
      $('lBrightVal').textContent = l.brightness ?? 16;
      $('lColor').value = l.color || 'green';
      $('lRate').value = String(l.rate_hz || 10);
      $('lRot').value = String(l.rotation_deg || 0);
      $('lSerp').checked = !!l.serpentine;
      $('lMirX').checked = !!l.mirror_x;
      $('lMirY').checked = !!l.mirror_y;
      $('lStaticHex').value = l.static_code_hex || '0000000000000000';
      formHydrated.led = true;
    }

    if (!formHydrated.wifi && w.ap_ssid) {
      $('apEnabled').checked = !!w.ap_enabled;
      $('apSsid').value = w.ap_ssid || '';
      formHydrated.wifi = true;
    }
  }

  function updateTimeHint() {
    const ppm = Number($('tPpm').value) || 20;
    const drift = Number($('tDriftMs').value) || 10;
    const intS = Number($('tIntS').value) || 60;
    const lim = Math.floor((drift * 1000) / ppm);
    const valid = intS >= 10 && intS * 2 < lim;
    $('tPolicyHint').textContent = `Holdover limit: ${lim} s — interval ${intS}s ${valid ? '(valid < half)' : '(INVALID: must be < ' + Math.floor(lim / 2) + 's)'}`;
  }

  async function pollStatus() {
    try {
      const s = await api('/api/status');
      failCount = 0;
      renderStatus(s);
    } catch (_) {
      failCount++;
      if (failCount >= 2) {
        $('connDot').className = 'dot err';
        $('bannerStale').classList.remove('hidden');
      }
    }
  }

  async function loadProfiles() {
    try {
      const data = await api('/api/wifi/profiles');
      const box = $('profileList');
      box.innerHTML = '';
      const profs = (data.profiles || []).slice().sort((a, b) => a.priority - b.priority);
      if (profs.length === 0) {
        box.innerHTML = '<div class="muted small">No saved Wi-Fi profiles.</div>';
        return;
      }
      profs.forEach((p, idx) => {
        const div = document.createElement('div');
        div.className = 'list-item';
        div.innerHTML = `<div><strong>${escapeHtml(p.ssid)}</strong> <span class="muted small">pri ${p.priority}</span></div>`;
        const acts = document.createElement('div');
        acts.className = 'row-gap';
        const btnConn = makeBtn('Connect', 'btn btn-sm', async () => {
          try { await api('/api/wifi/connect', { method: 'POST', json: { ssid: p.ssid } }); showToast('Connecting to ' + p.ssid); } catch (e) { showToast(e.message, true); }
        });
        const btnUp = makeBtn('↑', 'btn btn-sm', async () => {
          if (idx === 0) return;
          const order = profs.map((x) => x.ssid);
          [order[idx - 1], order[idx]] = [order[idx], order[idx - 1]];
          try { await api('/api/wifi/profiles/reorder', { method: 'POST', json: { order } }); loadProfiles(); } catch (e) { showToast(e.message, true); }
        });
        const btnDel = makeBtn('Del', 'btn btn-sm btn-danger', async () => {
          try { await api('/api/wifi/profiles?ssid=' + encodeURIComponent(p.ssid), { method: 'DELETE' }); showToast('Deleted ' + p.ssid); loadProfiles(); } catch (e) { showToast(e.message, true); }
        });
        acts.append(btnConn, btnUp, btnDel);
        div.appendChild(acts);
        box.appendChild(div);
      });
    } catch (_) {}
  }

  async function pollScan() {
    try {
      const data = await api('/api/wifi/scan');
      if (data.deferred_locked) {
        $('scanStatus').textContent = 'Scan blocked while Recording Lock is ON.';
        return;
      }
      $('scanStatus').textContent = data.in_progress ? 'Scanning...' : `Found ${(data.networks || []).length} networks`;
      const box = $('scanList');
      box.innerHTML = '';
      (data.networks || []).forEach((n) => {
        const div = document.createElement('div');
        div.className = 'list-item';
        div.innerHTML = `<span>${escapeHtml(n.ssid || '<hidden>')}</span><span class="muted small">${n.rssi} dBm</span>`;
        const b = makeBtn('Use', 'btn btn-sm', () => { $('wSsid').value = n.ssid; });
        div.appendChild(b);
        box.appendChild(div);
      });
      if (data.in_progress) setTimeout(pollScan, 1200);
    } catch (_) {}
  }

  async function loadLogs() {
    try {
      const data = await api('/api/logs?format=json&limit=50');
      const tb = $('logsTbody');
      tb.innerHTML = '';
      (data.events || []).slice().reverse().forEach((ev) => {
        const tr = document.createElement('tr');
        tr.innerHTML = `<td>${ev.seq}</td><td>${(ev.uptime_us / 1e6).toFixed(2)}</td><td class="mono">${ev.utc_iso || ''}</td><td>${ev.segment_id}</td><td><strong>${escapeHtml(ev.event_type)}</strong></td><td>${ev.param1}</td><td>${ev.param2}</td><td>${escapeHtml(ev.detail || '')}</td>`;
        tb.appendChild(tr);
      });
    } catch (_) {}
  }

  function makeBtn(label, cls, fn) {
    const b = document.createElement('button');
    b.type = 'button'; b.className = cls; b.textContent = label; b.onclick = fn;
    return b;
  }

  function escapeHtml(s) {
    return String(s).replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
  }

  // Event bindings
  document.querySelectorAll('.tab').forEach((btn) => {
    btn.onclick = () => {
      document.querySelectorAll('.tab, .tab-panel').forEach((x) => x.classList.remove('active'));
      btn.classList.add('active');
      $('tab-' + btn.dataset.tab).classList.add('active');
      if (btn.dataset.tab === 'wifi') loadProfiles();
      if (btn.dataset.tab === 'system') loadLogs();
    };
  });

  $('btnAuth').onclick = () => {
    if (token) {
      token = ''; sessionStorage.removeItem('clapper_token'); updateAuthButton(); showToast('Signed out');
    } else {
      openLoginModal();
    }
  };
  $('btnLoginCancel').onclick = () => $('loginModal').classList.add('hidden');
  $('formLogin').onsubmit = async (e) => {
    e.preventDefault();
    try {
      const res = await fetch('/api/auth/login', {
        method: 'POST', headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ password: $('loginPw').value })
      });
      const data = await res.json();
      if (!res.ok || !data.token) throw new Error(data.error || 'Login failed');
      token = data.token;
      sessionStorage.setItem('clapper_token', token);
      updateAuthButton();
      $('loginModal').classList.add('hidden');
      showToast('Signed in as admin');
    } catch (err) { showToast(err.message, true); }
  };

  $('btnLockToggle').onclick = async () => {
    const target = !(lastStatus && lastStatus.recording_lock);
    try {
      await api('/api/lock', { method: 'POST', json: { locked: target } });
      showToast(`Recording Lock ${target ? 'ON' : 'OFF'}`);
      pollStatus();
    } catch (err) { showToast(err.message, true); }
  };

  $('btnScanWifi').onclick = async () => {
    try {
      await api('/api/wifi/scan', { method: 'POST', json: {} });
      $('scanStatus').textContent = 'Scanning...';
      setTimeout(pollScan, 1000);
    } catch (err) { showToast(err.message, true); }
  };

  $('formAddProfile').onsubmit = async (e) => {
    e.preventDefault();
    try {
      await api('/api/wifi/profiles', {
        method: 'POST',
        json: { ssid: $('wSsid').value.trim(), password: $('wPass').value, priority: Number($('wPri').value) }
      });
      $('wPass').value = '';
      showToast('Profile saved');
      loadProfiles();
    } catch (err) { showToast(err.message, true); }
  };

  $('btnStaDisconnect').onclick = async () => {
    try { await api('/api/wifi/disconnect', { method: 'POST', json: {} }); showToast('STA disconnected'); } catch (err) { showToast(err.message, true); }
  };

  $('formAp').onsubmit = async (e) => {
    e.preventDefault();
    try {
      const payload = { ap_enabled: $('apEnabled').checked, ap_ssid: $('apSsid').value.trim() };
      if ($('apPass').value) payload.ap_password = $('apPass').value;
      await api('/api/wifi/ap', { method: 'POST', json: payload });
      $('apPass').value = '';
      showToast('AP settings updated');
    } catch (err) { showToast(err.message, true); }
  };

  $('btnSyncNow').onclick = async () => {
    try {
      $('syncFeedback').textContent = 'Sync requested...';
      await api('/api/time/sync', { method: 'POST', json: {} });
      showToast('NTP sync triggered');
    } catch (err) { $('syncFeedback').textContent = err.message; showToast(err.message, true); }
  };

  ['tPpm', 'tDriftMs', 'tIntS'].forEach((id) => $(id).addEventListener('input', updateTimeHint));

  $('formTime').onsubmit = async (e) => {
    e.preventDefault();
    try {
      await api('/api/time/config', {
        method: 'POST',
        json: {
          source_mode: $('tSourceMode').value,
          ntp_server_1: $('tNtp1').value.trim(),
          ntp_server_2: $('tNtp2').value.trim(),
          ntp_interval_s: Number($('tIntS').value),
          assumed_ppm: Number($('tPpm').value),
          holdover_drift_budget_ms: Number($('tDriftMs').value),
          max_u_sync_ms: Number($('tMaxUSync').value)
        }
      });
      showToast('Time policy saved');
    } catch (err) { showToast(err.message, true); }
  };

  $('lBright').oninput = () => { $('lBrightVal').textContent = $('lBright').value; };

  $('formLed').onsubmit = async (e) => {
    e.preventDefault();
    try {
      await api('/api/led', {
        method: 'POST',
        json: {
          mode: $('lMode').value,
          brightness: Number($('lBright').value),
          color: $('lColor').value,
          rate_hz: Number($('lRate').value),
          rotation_deg: Number($('lRot').value),
          serpentine: $('lSerp').checked,
          mirror_x: $('lMirX').checked,
          mirror_y: $('lMirY').checked,
          static_code_hex: $('lStaticHex').value.trim()
        }
      });
      showToast('LED settings applied');
      pollStatus();
    } catch (err) { showToast(err.message, true); }
  };

  $('btnLedDefaults').onclick = async () => {
    try {
      await api('/api/led', { method: 'POST', json: { restore_defaults: true } });
      formHydrated.led = false;
      showToast('LED defaults restored');
      pollStatus();
    } catch (err) { showToast(err.message, true); }
  };

  $('formAdmPw').onsubmit = async (e) => {
    e.preventDefault();
    try {
      await api('/api/auth/password', {
        method: 'POST',
        json: { old_password: $('pOld').value, new_password: $('pNew').value }
      });
      $('pOld').value = ''; $('pNew').value = '';
      showToast('Admin password updated');
      pollStatus();
    } catch (err) { showToast(err.message, true); }
  };

  $('formImportCfg').onsubmit = async (e) => {
    e.preventDefault();
    const f = $('cfgFile').files[0];
    if (!f) return showToast('Select a JSON config file', true);
    try {
      const obj = JSON.parse(await f.text());
      await api('/api/config', { method: 'POST', json: obj });
      formHydrated = { wifi: false, time: false, led: false };
      showToast('Configuration imported');
      pollStatus();
    } catch (err) { showToast(err.message, true); }
  };

  $('btnRestart').onclick = async () => {
    if (!confirm('Restart the ESP32-S3 device?')) return;
    try { await api('/api/system/restart', { method: 'POST', json: {} }); showToast('Restarting...'); } catch (err) { showToast(err.message, true); }
  };

  $('btnFactoryReset').onclick = async () => {
    const word = prompt('Type RESET to confirm factory reset (erases Wi-Fi, logs, and passwords):');
    if (word !== 'RESET') return;
    try { await api('/api/system/reset', { method: 'POST', json: { confirm: true } }); showToast('Factory reset initiated...'); } catch (err) { showToast(err.message, true); }
  };

  $('btnFlushLogs').onclick = async () => {
    try {
      const res = await api('/api/logs/flush', { method: 'POST', json: {} });
      showToast(`Saved ${res.flushed ?? 0} RAM event(s) to flash`);
      pollStatus();
      loadLogs();
    } catch (err) { showToast(err.message, true); }
  };

  $('btnRefreshLogs').onclick = loadLogs;

  updateAuthButton();
  pollStatus();
  setInterval(pollStatus, 1000);
})();
