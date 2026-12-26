// Match hosts: community-run battle servers. Requests to approve, the hosts,
// held results and taking back payouts. Route: #/hosts or #/hosts/<host id>.
// What a host says about itself is only that: every value is marked
// "measured" (by this server) or "reported" (by the host's agent).
(() => {
  const { $, el, api, postJSON, fmt, when, ago, card, chip, table, link, playerLink, modeName, act, setBadge, duration } = Admin;
  const STATE_KIND = { pending: 'warn', trial: '', trusted: 'good', paused: 'warn', refused: 'bad', blocked: 'bad' };
  const state = (s) => chip(s, STATE_KIND[s]);
  const measured = () => chip('measured', 'good');
  const reported = () => chip('reported', 'warn');
  let current = ''; // the host on screen

  const button = (text, run, kind) => el('button', { class: 'btn small' + (kind ? ' ' + kind : ''), type: 'button', onclick: run }, text);
  const post = async (path, body, ok) => { if (await act(() => postJSON(path, body), null, ok) !== undefined) Admin.refresh(); };

  function connection(h) {
    if (!h.live.connected) return el('span', {}, chip('offline', 'bad'), h.last_seen ? [' seen ', ago(h.last_seen), ' ago'] : '');
    return chip('connected', 'good');
  }
  const hostLink = (h) => link(`${h.code} · ${h.owner_name || h.owner.slice(0, 8)}`, 'hosts', h.id);

  function heldTable(rows, withHost) {
    const cols = ['When', ...(withHost ? ['Host'] : []), 'Player', 'Kind', { label: 'Why held', wrap: true }, { label: 'Reported', wrap: true }, 'Battle', ''];
    return table(cols, rows.map((r) => [when(r.at), ...(withHost ? [link(r.host.slice(0, 8), 'hosts', r.host)] : []), playerLink(r.pid, r.name), r.kind, r.reasons,
      Object.entries(r.values).map(([k, v]) => `${k} ${v}`).join(', '), el('span', { class: 'mono', title: r.match }, r.match.slice(0, 8)),
      r.status === 'held'
        ? el('span', {}, button('Pay', () => { if (confirm('Pay this result as it is?')) post(`/hosts/held/${r.id}`, { release: true }, 'Paid.'); }), ' ',
          button('Reject', () => post(`/hosts/held/${r.id}`, { release: false }, 'Rejected.'), 'danger'))
        : el('span', {}, chip(r.status, r.status === 'released' ? 'good' : 'bad'), ' ', r.by)]), 'Nothing is held.');
  }

  async function loadList() {
    const d = await api('/hosts');
    setBadge('hosts', d.requests);
    const hosts = d.hosts || [];
    const requests = hosts.filter((h) => h.state === 'pending');
    const others = hosts.filter((h) => h.state !== 'pending');
    const approved = others.filter((h) => h.state === 'trial' || h.state === 'trusted');
    $('hoCards').replaceChildren(
      card('Requests waiting', fmt(d.requests)),
      card('Approved hosts', fmt(approved.length), false, `${fmt(approved.filter((h) => h.live.connected).length)} connected`),
      card('Matches on them now', fmt(others.reduce((n, h) => n + h.live.running, 0))),
      card('Held results', fmt((d.held || []).length), false, 'not paid until decided'));
    $('hoNoFiles').classList.toggle('hidden', !!d.files);
    $('hoRequests').replaceChildren(table(['Code', 'Owner', 'Asked', 'Country (measured)', { label: 'Machine (reported)', wrap: true }, 'Self-test (reported)'],
      requests.map((h) => {
        const m = h.reported.machine || {}; const t = h.reported.self_test || {};
        return [link(h.code, 'hosts', h.id), playerLink(h.owner, h.owner_name), when(h.requested_at), h.country,
          `${m.cpu_model || '?'}, ${m.cpus || '?'} CPUs, ${fmt(Math.round((m.mem_total_mb || 0) / 1024))} GB`,
          t.ok ? chip('passed', 'good') : chip(t.error ? 'failed' : 'not run', 'bad')];
      }), 'No request is waiting.'));
    $('hoHosts').replaceChildren(table(['Host', 'State', 'Connection', { label: 'Running', num: true }, { label: 'Round trip', num: true }, 'UDP', 'Files', { label: 'Matches', num: true }, { label: 'Held', num: true }],
      others.map((h) => [hostLink(h), el('span', {}, state(h.state), h.draining ? [' ', chip('draining', 'warn')] : '', h.operator_run ? [' ', chip('operator-run', 'good')] : '', h.changed ? [' ', chip('changed', 'warn')] : ''),
        connection(h), h.live.running, h.rtt_ms ? h.rtt_ms.toFixed(0) + ' ms' : null,
        h.udp_ok ? chip('reachable', 'good') : chip(h.measured_at ? 'blocked' : 'not tested', 'warn'),
        h.files_ok ? chip('match', 'good') : chip('differ', 'bad'), h.matches, h.held]), 'No host has joined.'));
    $('hoHeld').replaceChildren(heldTable(d.held || [], true));
    if (document.activeElement !== $('hoPolicy')) $('hoPolicy').value = d.policy;
  }

  // facts: rows of [label, value, source chip].
  const facts = (rows) => table(['', { label: 'Value', wrap: true }, 'Source'], rows.filter((r) => r[1] != null && r[1] !== '').map(([k, v, src]) => [k, v, src()]));
  const section = (title, ...kids) => el('section', { class: 'panel' }, el('h2', {}, title), ...kids);

  function actions(h) {
    const run = (action, ok, extra) => post(`/hosts/${h.id}`, { action, ...extra }, ok);
    const sure = (text, action, ok) => () => { if (confirm(text)) run(action, ok); };
    const check = `Code ${h.code}: the owner must see this same code on their machine.`;
    const by = {
      pending: [button('Approve (trial)', sure(`Approve this host on trial?\n\n${check}`, 'approve', 'Approved.'), 'primary'), button('Approve as trusted', sure(`Approve as trusted?\n\n${check}`, 'trust', 'Approved.'))],
      trial: [button('Trust', sure('Trust this host? Its results count for the leaderboard and it may run as many matches as it offers.', 'trust', 'Trusted.'), 'primary'), button('Pause', () => run('pause', 'Paused.'))],
      trusted: [button('Put on trial', () => run('trial', 'On trial.')), button('Pause', () => run('pause', 'Paused.'))],
      paused: [button('Resume', sure(`Resume? This accepts the address ${h.ip}, the machine and the files as they are now.`, 'resume', 'Resumed.'), 'primary')],
      refused: [],
      blocked: [button('Unblock', () => run('unblock', 'Unblocked: the owner may ask again.'))],
    }[h.state] || [];
    if (['pending', 'trial', 'trusted', 'paused'].includes(h.state)) by.push(button('Refuse', sure('Refuse this host? Its matches stop.', 'refuse', 'Refused.'), 'danger'));
    if (h.state !== 'blocked') by.push(button('Block', sure('Block this host and its owner? Its matches stop and the owner cannot ask again.', 'block', 'Blocked.'), 'danger'));

    const limit = el('input', { type: 'number', min: 0, max: 100, value: h.max_matches, 'aria-label': 'Match limit', style: 'width:80px' });
    const note = el('input', { type: 'text', maxlength: 500, value: h.note || '', 'aria-label': 'Note', style: 'flex:1;min-width:220px' });
    return section('Decide',
      el('div', { class: 'row' }, ...by),
      el('div', { class: 'row' }, 'Match limit ', limit, button('Set', () => run('limit', 'Limit set.', { value: Number(limit.value) })),
        el('span', { class: 'muted' }, '0 = what the host offers (2 while on trial)')),
      el('div', { class: 'row' },
        button(h.draining ? 'Stop draining' : 'Drain (no new matches)', () => run(h.draining ? 'undrain' : 'drain', 'Done.')),
        button('Stop its matches', sure('Stop every match on this host now? Its players lose the match.', 'stop', 'Stopping.'), 'danger'),
        button(h.operator_run ? 'Unmark operator-run' : 'Mark operator-run', sure(h.operator_run ? 'Treat as a community host again?' : 'Mark as run by the operator? Operator-run hosts also get matches with a single player.', h.operator_run ? 'community_run' : 'operator_run', 'Done.')),
        button('Test connection now', () => run('probe', 'The test runs within a few seconds.'))),
      el('div', { class: 'row' }, note, button('Save note', () => run('note', 'Saved.', { note: note.value }))));
  }

  function undoPanel(h, paid) {
    const from = el('input', { type: 'datetime-local', 'aria-label': 'From (UTC)' });
    const to = el('input', { type: 'datetime-local', 'aria-label': 'To (UTC)' });
    const out = el('div', {});
    const run = async (apply) => {
      const d = await act(() => postJSON(`/hosts/${h.id}/undo`, { from: from.value, to: to.value, apply }), null, apply ? 'Taken back.' : 'Preview below.');
      if (!d) return;
      const short = d.players.some((p) => p.credits_short || p.free_xp_short);
      out.replaceChildren(table(['Player', { label: 'Results', num: true }, { label: 'Credits', num: true }, { label: 'Free XP', num: true }, { label: 'Rank XP', num: true }, { label: 'Ship XP', num: true }, { label: 'Already spent', num: true }],
        d.players.map((p) => [playerLink(p.pid, p.name), p.results, fmt(p.credits), fmt(p.free_xp), fmt(p.xp), fmt(p.ship_xp), p.credits_short || p.free_xp_short ? `${fmt(p.credits_short)} cr, ${fmt(p.free_xp_short)} XP` : null]), 'Nothing was paid in this time.'),
        short ? el('div', { class: 'muted' }, 'Balances stop at zero: what a player already spent is not taken.') : null,
        !d.applied && d.players.length ? button('Take these back', () => { if (confirm('Take these payouts back? This cannot be reversed.')) run(true); }, 'danger') : null);
    };
    return section('Payouts',
      el('div', { class: 'muted' }, `${fmt(paid.results)} results paid, ${fmt(paid.credits)} credits.`),
      el('div', { class: 'row' }, 'From (UTC) ', from, ' to ', to, button('Preview taking back', () => run(false))),
      el('div', { class: 'muted' }, 'Empty times mean all of it. Contract and career progress stay.'), out);
  }

  async function loadHost(id) {
    // A refresh would empty the fields and the preview being looked at.
    const d = await api('/hosts/' + encodeURIComponent(id));
    const h = d.host; const o = d.owner; const r = h.reported; const m = r.machine || {}; const f = r.files || {}; const t = r.self_test || {};
    current = id;
    const gb = (mb) => (mb ? (mb / 1024).toFixed(1) + ' GB' : null);
    const parts = [
      el('div', { class: 'row' }, link('All hosts', 'hosts'), el('h2', {}, `Host ${h.code}`), state(h.state), connection(h), h.operator_run ? chip('operator-run', 'good') : null),
      h.pause_reason && h.state === 'paused' ? el('div', { class: 'banner' }, 'Paused: ' + h.pause_reason) : null,
      h.changed ? el('div', { class: 'banner' }, h.changed) : null,
      actions(h),
      section('Owner',
        facts([
          ['Player', playerLink(o.pid, o.name), measured],
          ['Account since', o.created_at ? when(o.created_at) : 'unknown', measured],
          ['Results on record', fmt(o.matches), measured],
          ['Fair-play flagged matches', fmt(o.fair_play_flagged), measured],
          ['Banned', o.banned ? chip('yes', 'bad') : 'no', measured],
          ['Other hosts', (o.other_hosts || []).length ? el('span', {}, ...o.other_hosts.flatMap((x) => [link(x.id.slice(0, 8), 'hosts', x.id), ' ', state(x.state), ' '])) : 'none', measured],
        ]),
        el('h3', {}, 'History of this host'),
        table(['When', 'Who', 'What', { label: 'Details', wrap: true }], (o.history || []).map((x) => [when(x.at), x.actor, x.action, Admin.auditText(x.details)]), 'Nothing yet.')),
      section('Location and connection', facts([
        ['Address', h.ip, measured],
        ['Approved address', h.approved_ip, measured],
        ['Country', h.country, measured],
        ['Provider', h.provider, measured],
        ['Round trip to this server', h.rtt_ms ? h.rtt_ms.toFixed(1) + ' ms' : 'not yet', measured],
        ['Match ports reachable (UDP)', h.udp_ok ? chip('yes', 'good') : chip(h.measured_at ? 'no' : 'not tested', 'warn'), measured],
        ['UDP packet loss', h.measured_at ? h.loss_pct.toFixed(0) + ' %' : null, measured],
        ['Last UDP test', h.measured_at ? when(h.measured_at) : null, measured],
        ['Last contact', h.last_seen ? when(h.last_seen) : 'never', measured],
        ['Port range', r.port_start ? `${r.port_start}-${r.port_end}` : null, reported],
      ])),
      section('Machine', facts([
        ['Key fingerprint', el('span', { class: 'mono' }, h.fingerprint), measured],
        ['System', m.os, reported], ['Kernel', m.kernel, reported], ['Architecture', m.arch, reported],
        ['Processor', m.cpu_model, reported], ['CPUs', m.cpus, reported],
        ['Memory', gb(m.mem_total_mb), reported], ['Free disk', gb(m.disk_free_mb), reported],
        ['Agent version', r.agent_version, reported], ['Wine', r.wine_version, reported],
        ['Matches it offers', r.max_matches || 'as many as fit', reported],
        ['Free slots now', h.live.connected ? `${h.live.running} running of ${h.live.limit}` : null, reported],
        ['CPU in use', h.live.connected ? h.live.cpu_used.toFixed(1) + ' cores' : null, reported],
      ])),
      section('Game files', el('div', { class: 'muted' }, 'The host compares its own files with the list this server publishes; a changed host could claim anything.'), facts([
        ['Published list', d.published ? el('span', { class: 'mono' }, d.published.slice(0, 16)) : chip('none published', 'bad'), measured],
        ['Result', h.files_ok ? chip('same as published', 'good') : chip('differ', 'bad'), reported],
        ['Files checked', fmt(f.total), reported], ['Missing', fmt(f.missing), reported], ['Changed', fmt(f.changed), reported],
        ['Examples', (f.examples || []).join(', '), reported],
      ])),
      section('Self-test', facts([
        ['Result', t.ok ? chip('passed', 'good') : chip(t.error ? 'failed' : 'not run', 'bad'), reported],
        ['Error', t.error, reported],
        ['Test match', t.map ? `${t.map} (${modeName(t.mode)})` : null, reported],
        ['Time to ready', t.ready_seconds ? duration(t.ready_seconds) : null, reported],
        ['CPU', t.cpu_percent ? t.cpu_percent.toFixed(0) + ' % of one core' : null, reported],
        ['Memory', t.memory_mb ? fmt(t.memory_mb) + ' MB' : null, reported],
      ])),
      section('Held results', heldTable(d.held || [], false)),
      section('Client records',
        el('div', { class: 'muted' }, `Each player's own game reports what it received. ${fmt(d.telemetry.checked)} paid results of the last 30 days checked.`),
        table(['When', 'Player', { label: 'Paid', num: true }, { label: 'Client says', num: true }, 'Battle'],
          (d.telemetry.mismatches || []).map((x) => [when(x.at), playerLink(x.pid, x.name), fmt(x.paid), x.client < 0 ? 'no record' : fmt(x.client), el('span', { class: 'mono', title: x.match }, x.match.slice(0, 8))]), 'No differences.')),
      undoPanel(h, d.paid),
      section('Matches', table(['When', 'Mode', 'Map', 'Status', ''], (d.matches || []).map((x) => [when(x.created_at), modeName(x.mode), x.map, x.status, link('open', 'match', x.id)]), 'No match yet.')),
    ];
    $('hoDetail').replaceChildren(...parts.filter(Boolean));
  }

  Admin.page({
    id: 'hosts', title: 'Match hosts', group: 'Live', order: 40, auto: (arg) => (arg ? 0 : 10),
    html: `
      <div id="hoList">
        <div class="grid" id="hoCards"></div>
        <div class="banner hidden" id="hoNoFiles">No game file list is published on this server, so no host can pass. Run scripts/make-host-files.sh.</div>
        <section class="panel"><h2>Requests waiting</h2><div id="hoRequests"></div></section>
        <section class="panel"><h2>Hosts</h2><div id="hoHosts"></div></section>
        <section class="panel"><h2>Held results</h2><div class="muted">Results from hosts that did not pass the checks. Nothing is paid until you decide.</div><div id="hoHeld"></div></section>
        <section class="manage"><h2>When to use hosts</h2>
          <div class="muted" style="margin-bottom:8px">This server stays the fallback either way. Matches with a single player only go to operator-run hosts.</div>
          <div class="row"><select id="hoPolicy" aria-label="When to use hosts">
              <option value="overflow">Only when this server does not take the match</option>
              <option value="prefer">First, whenever a host may take the match</option>
            </select><button class="btn" id="hoPolicySave" type="button">Save</button></div>
        </section>
      </div>
      <div id="hoDetail" class="hidden"></div>`,
    init() {
      $('hoPolicySave').onclick = () => post('/hosts-policy', { policy: $('hoPolicy').value }, 'Saved.');
    },
    async load(arg) {
      $('hoList').classList.toggle('hidden', !!arg);
      $('hoDetail').classList.toggle('hidden', !arg);
      if (!arg) { current = ''; return loadList(); }
      if (arg !== current) $('hoDetail').replaceChildren();
      return loadHost(arg);
    },
  });
})();
