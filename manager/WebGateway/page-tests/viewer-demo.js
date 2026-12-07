// A stand-in for the gateway, for trying the Viewer without a manager: it answers api/journal?kind=services with
// generated lines in logviewer's format and sends a report of services through a fake EventSource. Loaded by
// viewer-demo.html before the page's own files. ?rate=N lines per second (default 200), ?history=N lines made
// before the start (default 50000).
(function () {
    'use strict';

    var params = new URLSearchParams(window.location.search);
    var rate = Number(params.get('rate') || 200);
    // ?slowAbove=N refuses a read of more than N lines as the journal server does when journalctl takes too long.
    var slowAbove = Number(params.get('slowAbove') || 0);
    window.demoReads = [];
    var historyLines = Number(params.get('history') || 50000);
    var services = ['radar_bridge', 'track_fusion', 'intercept_sender', 'keepalive', 'map_server'];
    var sources = {
        radar_bridge: ['RadarFrameReader', 'PlotPublisher'],
        track_fusion: ['TrackCorrelator', 'FusionCore', 'TrackPublisher'],
        intercept_sender: ['InterceptListSenderProcessor', 'InterceptListReceiver'],
        keepalive: ['KeepAliveHandler'],
        map_server: ['TileCache', 'MapRequestHandler']
    };
    var types = [[11, 'InterceptList'], [12, 'KeepAliveCommand'], [13, 'KeepAliveAnswer'], [20, 'TrackUpdate'],
                 [21, 'PlotBatch'], [30, 'MapTileRequest']];
    var entries = [];
    var maxEntries = 700000;
    var firstSeq = 0;
    var nextCorr = 1;
    var startUs = Date.now() * 1000 - historyLines * Math.round(1000000 / Math.max(1, rate));
    var clockUs = startUs;

    function pick(list, n) {
        return list[n % list.length];
    }

    function make(n) {
        var service = n % 17 === 0 ? 'pm' : pick(services, (n * 7) % 13);
        var priority = 6;
        var message;
        var roll = (n * 2654435761) % 1000;
        if (service === 'pm') {
            message = roll < 500 ? 'Action by elma from 127.0.0.1: restart track_fusion: accepted by the manager' :
                '[track_fusion] pid ' + (4000 + n % 50) + ' exited with code 0';
        } else if (roll < 15) {
            message = 'Plain text line from ' + service + ' without the usual header, n=' + n;
        } else {
            var level = roll < 40 ? 'ERROR' : roll < 110 ? 'WARN ' : roll < 400 ? 'DEBUG' : 'INFO ';
            var type = pick(types, n % 6);
            var corr = type[0] === 12 ? nextCorr++ : type[0] === 13 ? Math.max(1, nextCorr - 1) :
                (roll % 3 === 0 ? 0 : (n % 500) + 1);
            var tags = '[ZMQ][' + (type[0] < 20 ? 'PubIntercept' : type[0] < 30 ? 'PubTrack' : 'MapReq') + '][' +
                (n % 2 ? 'TX' : 'RX') + ']';
            if (roll % 11 === 0) {
                tags = '[HTTP][Client]';
            }
            message = '[' + level + '] ' + pick(sources[service], n) + ' ' + tags + ' type=' + type[0] + ' (' +
                type[1] + ') corr=' + corr + (roll % 5 === 0 ? ' size=' + (roll * 13) : '') +
                (level === 'ERROR' ? ' failed to deliver, retrying' : '');
            if (level === 'ERROR') {
                priority = 3;
            }
        }
        return {service: service, pid: 1000 + services.indexOf(service), priority: priority, message: message};
    }

    function generate(count, spacingUs) {
        for (var i = 0; i < count; i += 1) {
            var n = firstSeq + entries.length;
            var entry = make(n);
            clockUs += spacingUs * (0.5 + ((n * 40503) % 1000) / 1000);
            entry.timeUs = Math.round(clockUs);
            entries.push(entry);
        }
        if (entries.length > maxEntries) {
            var drop = entries.length - maxEntries;
            entries.splice(0, drop);
            firstSeq += drop;
        }
    }

    generate(historyLines, 1000000 / Math.max(1, rate));
    window.setInterval(function () {
        var nowUs = Date.now() * 1000;
        var due = Math.max(0, Math.round((nowUs - clockUs) * rate / 1000000));
        if (due > 0) {
            generate(due, (nowUs - clockUs) / due);
        }
    }, 250);

    var realFetch = window.fetch.bind(window);
    window.fetch = function (url, options) {
        var text = typeof url === 'string' ? url : url.url;
        if (text.indexOf('api/journal?kind=services') !== 0) {
            return realFetch(url, options).catch(function () {
                return new Response('{"error":"Not in the demo."}', {status: 404});
            });
        }
        var query = new URLSearchParams(text.slice(text.indexOf('?') + 1));
        var names = (query.get('value') || '').split(',');
        var lines = Math.max(1, Math.min(10000, Number(query.get('lines') || 50)));
        var cursor = query.get('cursor');
        window.demoReads.push(lines);
        if (slowAbove > 0 && lines > slowAbove) {
            var refusal = {outcome: 'refused', error: 'The manager\'s journal server could not read it: journalctl ' +
                'took longer than 5000 ms', detail: 'journalctl took longer than 5000 ms'};
            return Promise.resolve(new Response(JSON.stringify(refusal), {status: 502,
                headers: {'Content-Type': 'application/json'}}));
        }
        var wanted = [];
        var lastIndex = -1;
        if (cursor === null) {
            for (var i = entries.length - 1; i >= 0 && wanted.length < lines; i -= 1) {
                if (names.indexOf(entries[i].service) >= 0) {
                    wanted.unshift(entries[i]);
                    lastIndex = Math.max(lastIndex, i);
                }
            }
            lastIndex = entries.length - 1;
        } else {
            var after = Math.max(0, Number(cursor) - firstSeq + 1);
            lastIndex = after - 1;
            for (var j = after; j < entries.length && wanted.length < lines; j += 1) {
                lastIndex = j;
                if (names.indexOf(entries[j].service) >= 0) {
                    wanted.push(entries[j]);
                }
            }
        }
        var body = {
            entries: wanted,
            cursor: lastIndex >= 0 ? String(firstSeq + lastIndex) : (cursor || ''),
            full: wanted.length === lines
        };
        return Promise.resolve(new Response(JSON.stringify(body), {status: 200,
            headers: {'Content-Type': 'application/json'}}));
    };

    // The report that names the services, once a second.
    function FakeEventSource() {
        var self = this;
        this.handlers = {};
        window.setInterval(function () {
            var report = {machine: 'demo', services: services.map(function (name) {
                return {name: name, state: 'Running', alive: true, text: {}};
            })};
            (self.handlers.report || []).forEach(function (handler) {
                handler({data: JSON.stringify(report)});
            });
        }, 1000);
    }
    FakeEventSource.prototype.addEventListener = function (name, handler) {
        (this.handlers[name] = this.handlers[name] || []).push(handler);
    };
    window.EventSource = FakeEventSource;
}());
