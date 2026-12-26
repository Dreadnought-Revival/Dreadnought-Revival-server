// Queue: who is waiting for a match right now (queue_entries), the totals per
// mode and fleet type, and matches that are still forming.
(() => {
  const { $, el, api, card, chip, table, link, playerLink, ago, when, fmt, modeName, fleetName, setBadge, postJSON, act } = Admin;

  // Close the queue for an update (queue_close.go): waiting players are taken
  // out, anyone who queues is turned away; each gets the game's "server is
  // currently down" popup and this message as a Server line in chat.
  function renderClosed(q) {
    if (!q) return;
    const inp = $('quCloseMsg');
    if (!inp.value && document.activeElement !== inp) inp.value = q.default_message || '';
    $('quCloseState').replaceChildren(q.closed
      ? chip(q.since ? ['closed since ', when(q.since)] : 'closed', 'bad')
      : chip('open', 'good'));
    $('quClose').classList.toggle('hidden', !!q.closed);
    $('quOpen').classList.toggle('hidden', !q.closed);
  }

  async function load() {
    const [d, rs] = await Promise.all([api('/queue'), api('/restart').catch(() => null)]);
    const waiting = d.waiting || 0;
    renderClosed(d.queue_closed);
    const held = !!(rs && rs.pending && rs.hold_matches);
    $('quHold').classList.toggle('hidden', !held);
    $('quHold').textContent = held ? 'The queue is closed while a restart waits: it opens again with the restart.' : '';
    const oldest = (d.entries || []).filter((e) => e.status === 'waiting').map((e) => Admin.parseTime(e.since)).filter((t) => !isNaN(t)).sort((a, b) => a - b)[0];
    $('quCards').replaceChildren(
      card('Waiting', fmt(waiting), false, waiting ? 'in the queue now' : 'nobody is queued'),
      card('Longest wait', oldest ? Admin.duration((Date.now() - oldest) / 1000) : '—'),
      card('Queues in use', fmt((d.totals || []).length)),
      card('Matches forming', fmt((d.forming || []).length)));
    setBadge('queue', waiting, true);

    $('quTotals').replaceChildren(table(['Mode', 'Fleet', { label: 'Waiting', num: true }, 'Longest wait'],
      (d.totals || []).map((b) => [modeName(b.mode), fleetName(b.fleet_type), fmt(b.waiting), ago(b.oldest)]), 'No queues are filling.'));

    const entries = d.entries || [];
    $('quEntries').replaceChildren(table(['Player', 'Mode', 'Fleet', 'Squad', 'Status', 'Waiting'],
      entries.map((e) => [playerLink(e.pid, e.name), modeName(e.mode), fleetName(e.fleet_type),
        e.party ? chip(`${e.party.startsWith('pool:') ? 'pool' : 'squad'} of ${e.party_size}`) : 'solo',
        e.status === 'waiting' ? chip('waiting') : chip('being placed', 'warn'),
        el('span', { title: e.since }, ago(e.since))]), 'Nobody is in the queue.'));

    $('quForming').replaceChildren(...((d.forming || []).length ? d.forming.map((f) => el('div', { class: 'panel' },
      el('h3', {}, modeName(f.mode), ' on ', f.map || '?', ' ', chip(fleetName(f.fleet_type))),
      el('div', { class: 'muted' }, 'created ', when(f.created), ' · ', link('open match', 'match', f.id)),
      el('div', {}, ...(f.players.length ? f.players.flatMap((p, k) => (k ? [', ', playerLink(p.pid, p.name)] : [playerLink(p.pid, p.name)])) : ['no slots yet'])))) : [el('div', { class: 'muted' }, 'No match is forming.')]));
  }

  Admin.page({
    id: 'queue', title: 'Queue', group: 'Live', order: 30, auto: 5,
    html: `
      <div class="grid" id="quCards"></div>
      <div class="banner hidden" id="quHold"></div>
      <section class="manage"><h2>Close the queue</h2>
        <div class="muted" style="margin-bottom:8px">For an update: no new matches start, everyone waiting is taken out of the queue, and anyone who queues is turned away. Each gets the game's popup "The server is currently down. Please try again later." and this message as a Server line in chat. Running matches play on. A restart of mmogbrain opens the queue again.</div>
        <div class="row"><span id="quCloseState"></span></div>
        <div class="row"><input id="quCloseMsg" type="text" maxlength="300" style="flex:1;min-width:260px" aria-label="Message for players">
          <button class="btn danger" id="quClose" type="button">Close the queue</button><button class="btn" id="quOpen" type="button">Open the queue</button></div>
        <p id="quCloseResult" class="muted"></p>
      </section>
      <div class="split">
        <section><h2>By mode and fleet</h2><div id="quTotals"></div></section>
        <section><h2>Forming matches</h2><div id="quForming"></div></section>
      </div>
      <section><h2>Everyone queued</h2>
        <div class="muted" style="margin-bottom:8px">The matchmaker places players of one mode and fleet type together, a squad whole. "Being placed" is a player whose match is being started right now.</div>
        <div id="quEntries"></div></section>
      <style>#page-queue .split > section { margin-top: 0; }</style>`,
    init() {
      $('quClose').onclick = async () => {
        if (!confirm('Close the queue? Everyone waiting is taken out and told an update is coming.')) return;
        const d = await act(() => postJSON('/queue/close', { message: $('quCloseMsg').value.trim() }), 'quCloseResult',
          'The queue is closed.');
        if (d) { renderClosed(d); $('quCloseResult').textContent = `The queue is closed; ${fmt(d.taken_out || 0)} waiting player(s) taken out and told.`; }
      };
      $('quOpen').onclick = async () => {
        const d = await act(() => postJSON('/queue/open', {}), 'quCloseResult', 'The queue is open again.');
        if (d) renderClosed(d);
      };
    },
    load,
  });
})();
