// The Network view: who is connected to the network manager, the manager's broker, and what happened there.
// Written for Firefox 75. The server sends the newest status with its times as texts; this file puts them in the
// tables, tells from the reports which processes have gone quiet, and keeps the events.
(function () {
    'use strict';

    var noValue = '-';
    // As Göz: a process that sends heartbeats and has said nothing for this long is quiet.
    var quietAfterMs = 10000;
    // As Göz: without a new status for this long, the view says so and dims the last one.
    var staleAfterMs = 5000;
    // As many as the server keeps.
    var maxEvents = 500;

    var tileList = [
        {key: 'endpoint', title: 'Endpoint'},
        {key: 'upSince', title: 'Up since'},
        {key: 'forwarded', title: 'Forwarded / s'},
        {key: 'notDelivered', title: 'Not delivered'},
        {key: 'rejected', title: 'Rejected'}
    ];
    var columns = [
        {key: 'name', title: 'Name'},
        {key: 'state', title: 'State'},
        {key: 'address', title: 'Address'},
        {key: 'connectedFor', title: 'Connected for'},
        {key: 'messages', title: 'Messages', number: true},
        {key: 'rate', title: 'Rate', number: true},
        {key: 'lastMessage', title: 'Last message'}
    ];
    var states = {
        connected: {
            text: 'connected',
            className: 'state state-running',
            tip: 'Connected to the network manager'
        },
        quiet: {
            text: 'quiet',
            className: 'state state-starting',
            tip: 'Connected, but this process has sent nothing (no heartbeat) for a while'
        },
        unnamed: {
            text: 'no name yet',
            className: 'state state-stopped',
            tip: 'Connected but has sent nothing yet, so its name is unknown (a dealer that only receives stays like this)'
        }
    };
    var eventKinds = {
        joined: {label: 'joined', className: 'state-running'},
        left: {label: 'left', className: 'state-stopped'},
        takeover: {label: 'taken over', className: 'state-starting'},
        notDelivered: {label: 'not delivered', className: 'state-unhealthy'},
        rejected: {label: 'rejected', className: 'state-unhealthy'},
        connected: {label: 'connection', className: 'dim'},
        closed: {label: 'closed', className: 'dim'}
    };

    var element = document.createElement('section');
    element.className = 'view network';
    element.innerHTML =
        '<div class="tiles"></div>' +
        '<p class="note meta">Waiting for the network manager\'s status</p>' +
        '<p class="message failed stale-message" role="status" hidden></p>' +
        '<div class="scroll"><table><thead><tr></tr></thead><tbody class="dealers"></tbody></table></div>' +
        '<p class="empty-list no-dealers" hidden>Nothing is connected to the network manager.</p>' +
        '<div class="events-head"><p class="note">Events, newest first, the last ' + maxEvents + '</p>' +
        '<button type="button" class="small clear" title="Empty the event list (new events keep coming)">Clear' +
        '</button></div>' +
        '<div class="scroll"><table><thead><tr>' +
        '<th scope="col">Time</th><th scope="col">Event</th><th scope="col">Name</th><th scope="col">Detail</th>' +
        '</tr></thead><tbody class="events"></tbody></table></div>' +
        '<p class="empty-list no-events">No events.</p>';
    var tileBox = element.querySelector('.tiles');
    var meta = element.querySelector('.meta');
    var staleMessage = element.querySelector('.stale-message');
    var dealerBody = element.querySelector('.dealers');
    var noDealers = element.querySelector('.no-dealers');
    var eventBody = element.querySelector('.events');
    var noEvents = element.querySelector('.no-events');
    var headRow = element.querySelector('thead tr');

    var tiles = {};
    tileList.forEach(function (tile) {
        var box = tileBox.appendChild(document.createElement('div'));
        box.className = 'tile';
        var label = box.appendChild(document.createElement('span'));
        label.className = 'tile-label';
        label.textContent = tile.title;
        var value = box.appendChild(document.createElement('span'));
        value.className = 'tile-value';
        value.textContent = noValue;
        var detail = box.appendChild(document.createElement('span'));
        detail.className = 'tile-detail';
        tiles[tile.key] = {value: value, detail: detail};
    });

    columns.forEach(function (column) {
        var cell = headRow.appendChild(document.createElement('th'));
        cell.scope = 'col';
        cell.textContent = column.title;
        cell.className = column.number ? 'number' : '';
    });

    // The newest status, and when it came to the server by this browser's clock.
    var status = null;
    var statusAt = 0;
    var openedAt = Date.now();
    // The newest report's services, by name, for telling a quiet process.
    var services = {};
    // The row of each connection, by "dealer NAME" or "unnamed ADDRESS", so a status changes the cells in place.
    var rows = {};
    var lastSequence = 0;

    function setText(target, text) {
        if (target.textContent !== text) {
            target.textContent = text;
        }
    }

    function setClass(target, name) {
        if (target.className !== name) {
            target.className = name;
        }
    }

    function shown(text) {
        return text === null || text === undefined ? noValue : String(text);
    }

    function rateText(rate, unit) {
        return rate === null ? noValue : rate.toFixed(1) + unit;
    }

    // The time of day, with the date when it is not today.
    function clockText(ms) {
        if (!ms) {
            return noValue;
        }
        var time = new Date(ms);
        if (time.toDateString() !== new Date().toDateString()) {
            return time.toLocaleDateString() + ' ' + time.toLocaleTimeString();
        }
        return time.toLocaleTimeString();
    }

    // As Göz: a process that sends heartbeats, whose dealer has said nothing for quietAfterMs.
    function isQuiet(dealer) {
        var service = services[dealer.name];
        if (!service || (service.state !== 'Running' && service.state !== 'Unhealthy')) {
            return false;
        }
        return service.text.heartbeat !== null && dealer.lastMessageMs !== 0 &&
            status.nowMs - dealer.lastMessageMs > quietAfterMs;
    }

    function newRow() {
        var row = document.createElement('tr');
        var cells = {};
        columns.forEach(function (column) {
            cells[column.key] = row.appendChild(document.createElement('td'));
        });
        return {row: row, cells: cells};
    }

    function cellClass(key, values) {
        if (key === 'name') {
            return values.name === noValue ? 'empty' : 'name';
        }
        if (key === 'address') {
            return 'mono';
        }
        return key === 'messages' || key === 'rate' ? 'number' : '';
    }

    function fillRow(entry, values) {
        columns.forEach(function (column) {
            var cell = entry.cells[column.key];
            if (column.key === 'state') {
                var state = states[values.state];
                setText(cell, state.text);
                setClass(cell, state.className);
                if (cell.title !== state.tip) {
                    cell.title = state.tip;
                }
                return;
            }
            setText(cell, values[column.key]);
            setClass(cell, cellClass(column.key, values));
        });
    }

    function showConnections() {
        var list = [];
        status.dealers.forEach(function (dealer) {
            list.push({key: 'dealer ' + dealer.name, values: {
                name: dealer.name,
                state: isQuiet(dealer) ? 'quiet' : 'connected',
                address: dealer.address,
                connectedFor: shown(dealer.text.connectedFor),
                messages: String(dealer.messages),
                rate: rateText(dealer.perSecond, '/s'),
                lastMessage: shown(dealer.text.lastMessage)
            }});
        });
        status.unnamed.forEach(function (connection) {
            list.push({key: 'unnamed ' + connection.address, values: {
                name: noValue,
                state: 'unnamed',
                address: connection.address,
                connectedFor: shown(connection.text.connectedFor),
                messages: '0',
                rate: noValue,
                lastMessage: noValue
            }});
        });

        var seen = {};
        list.forEach(function (item, index) {
            var entry = rows[item.key];
            if (!entry) {
                entry = rows[item.key] = newRow();
            }
            fillRow(entry, item.values);
            // Rows stay in the status's order: the dealers, then the connections without a name.
            if (dealerBody.children[index] !== entry.row) {
                dealerBody.insertBefore(entry.row, dealerBody.children[index] || null);
            }
            seen[item.key] = true;
        });

        Object.keys(rows).forEach(function (key) {
            if (!seen[key]) {
                dealerBody.removeChild(rows[key].row);
                delete rows[key];
            }
        });
        noDealers.hidden = list.length > 0;
    }

    function showStatus() {
        var totals = status.totals;
        setText(tiles.endpoint.value, status.endpoint);
        setText(tiles.upSince.value, clockText(status.startedMs));
        setText(tiles.upSince.detail, status.text.upFor === null ? '' : 'up ' + status.text.upFor);
        setText(tiles.forwarded.value, rateText(status.forwardedPerSecond, ''));
        setText(tiles.forwarded.detail, totals.forwarded + ' in all');
        setText(tiles.notDelivered.value, String(totals.notDelivered));
        setText(tiles.rejected.value, String(totals.rejected));

        var connected = status.dealers.length + ' connected';
        if (status.unnamed.length > 0) {
            connected += ', ' + status.unnamed.length + ' without a name yet';
        }
        setText(meta, 'Status of ' + clockText(status.nowMs) + ' | ' + connected);
        showConnections();
    }

    function checkStale() {
        if (status === null) {
            if (Date.now() - openedAt > staleAfterMs) {
                setText(meta, 'No status from the network manager yet');
            }
            return;
        }

        var age = Date.now() - statusAt;
        var stale = age > staleAfterMs;
        setClass(element, stale ? 'view network stale' : 'view network');
        setText(staleMessage, stale ? 'No status from the network manager for ' + Math.floor(age / 1000) +
            's: this is the last one that came.' : '');
        staleMessage.hidden = !stale;
    }

    function addEvent(event) {
        var kind = eventKinds[event.kind] || {label: event.kind, className: ''};
        var row = document.createElement('tr');
        [
            {text: clockText(event.timeMs), className: 'mono dim'},
            {text: kind.label, className: kind.className},
            {text: event.name, className: kind.className},
            {text: event.text, className: 'dim'}
        ].forEach(function (cell) {
            var td = row.appendChild(document.createElement('td'));
            td.textContent = cell.text;
            td.className = cell.className;
        });
        eventBody.insertBefore(row, eventBody.firstChild);
    }

    function clearEvents() {
        while (eventBody.firstChild) {
            eventBody.removeChild(eventBody.firstChild);
        }
        noEvents.hidden = false;
    }

    // Only this list in this browser: the server keeps its events, and new ones keep coming.
    element.querySelector('.clear').addEventListener('click', clearEvents);

    window.Goz.on('network', function (data) {
        if (data.status === null) {
            return;
        }
        status = data.status;
        statusAt = Date.now() - (data.ageMs === null ? 0 : data.ageMs);
        showStatus();
        checkStale();
    });

    window.Goz.on('report', function (report) {
        services = {};
        report.services.forEach(function (service) {
            services[service.name] = service;
        });
        if (status !== null) {
            showConnections();
        }
    });

    // A stream opened again sends every kept event again: the ones already shown, or cleared, are left out. A server
    // that started again counts from 1, so its list replaces the one shown.
    window.Goz.on('brokerEvents', function (events) {
        if (events.length > 0 && events[events.length - 1].sequence < lastSequence) {
            clearEvents();
            lastSequence = 0;
        }
        events.forEach(function (event) {
            if (event.sequence > lastSequence) {
                addEvent(event);
                lastSequence = event.sequence;
            }
        });
        while (eventBody.children.length > maxEvents) {
            eventBody.removeChild(eventBody.lastChild);
        }
        noEvents.hidden = eventBody.children.length > 0;
    });

    window.setInterval(checkStale, 1000);

    window.Goz.addView({id: 'network', title: 'Network', element: element});
}());
