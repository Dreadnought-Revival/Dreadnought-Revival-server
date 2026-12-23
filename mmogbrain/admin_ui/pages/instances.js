// Battle servers: every host the control plane (dn-dedicated) is running,
// with its mode, map, players, state, battle log and match, and the stop action.
(() => {
  let shown = ''; // the setting the form was filled from; edits survive the refresh
  const gb = (b) => (b / 1073741824).toFixed(1) + ' GB';

  function renderLimit(l, error) {
    $('inLimitForm').classList.toggle('hidden', !l);
    if (!l) {
      $('inLimitNow').textContent = error ? 'The control plane does not answer.' : 'The running control plane (dn-dedicated) is too old to show or change the limit here.';
      return;
    }
    const limit = l.limit || 'no limit';
    $('inLimitNow').replaceChildren(
      el('b', {}, `${l.running} of ${limit} running`), ' ', chip(l.mode === 'auto' ? 'automatic' : l.mode === 'fixed' ? 'fixed number' : 'no limit'), ' ',
      l.refusing ? chip('no new server now: ' + l.refusing, 'warn') : chip('room for more', 'good'));
    $('inLimitWhy').textContent = `Automatic allows ${l.auto || 'any number'} now: ${l.by_memory || '?'} by memory (${gb(l.memory_total)}, ${gb(l.memory_free)} free), ${l.by_cpu || '?'} by processor (${l.cpus} cores` +
      (l.cpu_used >= 0 ? `, ${l.cpu_used.toFixed(1)} in use` : '') + (l.cpu_measured ? '; from what the running servers use' : '; by rule, until three servers have been measured') + ').';
    $('inLimitN').max = l.max;
    const key = l.mode + l.limit * (l.mode === 'fixed');
    if (key !== shown) {
      shown = key;
      $('inLimitMode').value = l.mode === 'auto' ? 'auto' : 'fixed';
      $('inLimitN').value = l.limit || l.auto || 1;
    }
    $('inLimitN').disabled = $('inLimitMode').value === 'auto';
  }

  const { $, el, api, card, chip, table, link, playerLink, ago, duration, parseTime, fmt, modeName, act, setBadge, when } = Admin;

  const stateChip = (i) => i.crashed ? chip('crashed: ' + i.crashed, 'bad') : i.ready ? chip('running', 'good') : chip(i.running ? 'starting' : 'stopped', 'warn');

  async function load() {
    const d = await api('/instances');
    renderLimit(d.limit, d.error);
    const list = (d.instances || []).slice().sort((a, b) => a.port - b.port);
    const crashed = list.filter((i) => i.crashed).length;
    $('inCards').replaceChildren(
      card('Battle servers', d.error ? '—' : fmt(list.length), false, d.error ? 'control plane not reachable' : 'listed by the control plane'),
      card('Ready', d.error ? '—' : fmt(list.filter((i) => i.ready && !i.crashed).length)),
      card('Crashed', d.error ? '—' : fmt(crashed), false, crashed ? 'still listed until stopped' : d.error ? '' : 'none'),
      card('Players inside', d.error ? '—' : fmt(list.reduce((n, i) => n + (i.players || []).length, 0))));
    $('inError').classList.toggle('hidden', !d.error);
    $('inError').textContent = d.error ? d.error + '. The list below is empty because the control plane did not answer, not because nothing is running.' : '';
    if (!d.error) setBadge('instances', list.length, !crashed);

    const rows = list.map((i) => {
      const players = (i.players || []).map((pid, k) => playerLink(pid, (i.player_names || [])[k]));
      const who = el('span', {}, ...players.flatMap((p, k) => (k ? [', ', p] : [p])));
      const t = parseTime(i.started_at);
      // Who the server was started for, and who joined it later (match_members).
      const roster = i.roster || [];
      const names = (list) => list.length ? el('span', {}, ...list.flatMap((r, k) => [k ? ', ' : '', playerLink(r.pid, r.name),
        r.late ? el('span', { class: 'muted' }, ' (', when(r.assigned), ')') : ''])) : '—';
      const started = names(roster.filter((r) => !r.late)), later = names(roster.filter((r) => r.late));
      const stop = el('button', { class: 'btn danger small', type: 'button', onclick: async (ev) => {
        if (!confirm(`Stop the battle server on port ${i.port}?\nPlayers in it are sent back to the hangar.`)) return;
        ev.target.disabled = true;
        await act(() => api('/instances/' + encodeURIComponent(i.id), { method: 'DELETE' }), null, `Stopped the server on port ${i.port}.`);
        Admin.refresh();
      } }, 'Stop');
      return [el('span', { class: 'mono' }, String(i.port)), modeName(i.game_mode), i.map || '—', players.length ? who : '—', started, later, stateChip(i),
        isNaN(t) ? '—' : el('span', { title: i.started_at }, duration((Date.now() - t) / 1000)),
        i.match_ref ? link('Match', 'match', i.match_ref) : (i.match_id ? el('span', { class: 'muted', title: 'No match row carries this id' }, 'no match row') : '—'),
        i.log ? link('Log', 'logs', i.log) : '—', stop];
    });
    $('inTable').replaceChildren(table(['Port', 'Mode', 'Map', { label: 'Players', wrap: true }, { label: 'Started by', wrap: true }, { label: 'Joined later', wrap: true }, 'State', 'Up for', 'Match', 'Battle log', ''], rows,
      d.error ? 'Nothing to show.' : 'No battle servers running.'));
  }

  Admin.page({
    id: 'instances', title: 'Battle servers', group: 'Live', order: 20, auto: 10,
    html: `
      <div class="grid" id="inCards"></div>
      <div class="banner hidden" id="inError"></div>
      <section class="manage"><h2>Limit</h2>
        <div id="inLimitNow"></div><div class="muted" id="inLimitWhy" style="margin-top:6px"></div>
        <div id="inLimitForm">
          <div class="fields"><label>Mode<select id="inLimitMode"><option value="auto">Automatic</option><option value="fixed">Fixed number</option></select></label>
            <label>Battle servers at once<input id="inLimitN" type="number" min="1" step="1"></label></div>
          <div class="row"><button class="btn primary" id="inLimitSave" type="button">Save</button></div>
          <div class="muted">Applies at once and stays after a restart. Lowering it stops no running match; new ones wait until enough have finished. A fixed number is not checked against the processor, but no server starts without enough free memory.</div>
        </div>
        <p id="inLimitMsg"></p>
      </section>
      <section><h2>Running hosts</h2>
        <div class="muted" style="margin-bottom:8px">Every battle server the control plane is running. A crashed host can stay listed until it is stopped (Wine's debugger keeps it alive); the state comes from its battle log.</div>
        <div id="inTable"></div>
      </section>`,
    init() {
      $('inLimitMode').onchange = () => { $('inLimitN').disabled = $('inLimitMode').value === 'auto'; };
      $('inLimitSave').onclick = async () => {
        const auto = $('inLimitMode').value === 'auto', n = Number($('inLimitN').value);
        if (!auto && !(Number.isInteger(n) && n >= 1)) { $('inLimitMsg').textContent = 'Enter a whole number of 1 or more.'; return; }
        if (!confirm(auto ? 'Let the server work out the limit from the hardware?' : `Allow at most ${n} battle servers at once?`)) return;
        $('inLimitSave').disabled = true;
        await act(() => Admin.postJSON('/instances/limit', { limit: auto ? -1 : n }), $('inLimitMsg'), 'Saved.');
        $('inLimitSave').disabled = false; shown = '';
        Admin.refresh();
      };
    },
    load,
  });
})();
