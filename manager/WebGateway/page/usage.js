// The Usage view: the CPU, memory, GPU and VRAM of every service in one set of large graphs, a line of its own colour
// for each, as Göz's "Resource usage" window shows them; the Service view's Pop out opens it in a tab of its own.
// Tick the services to graph; All and None tick every one or none; a double-click on a name shows only that one.
// Written for Firefox 75. The first time it is shown it asks the server for the last 15 minutes of every service,
// then adds each report.
(function () {
    'use strict';

    var charts = window.Goz.charts;
    var keepMs = charts.keepMs;
    var maxSamples = charts.maxSamples;
    // Copies: each span gets this view's button. Göz's window starts on 5 minutes.
    var spans = charts.spans.map(function (span) {
        return {ms: span.ms, label: span.label};
    });
    var spanMs = spans[1].ms;

    var element = document.createElement('section');
    element.className = 'view usage';
    element.innerHTML =
        '<div class="usage-layout">' +
        '<div class="usage-side">' +
        '<div class="service-spans" role="group" aria-label="Time the graphs show"></div>' +
        '<p class="usage-heading">Services</p>' +
        '<ul class="usage-list" title="Tick the services to graph; double-click a name to show only that one">' +
        '</ul>' +
        '<p class="note usage-empty">No service has figures in this time yet.</p>' +
        '<div class="usage-buttons"><button type="button" class="secondary usage-all">All</button>' +
        '<button type="button" class="secondary usage-none">None</button></div>' +
        '</div>' +
        '<div class="usage-graphs"></div>' +
        '</div>' +
        '<p class="note">Hover a graph to read each service\'s value at that moment, largest first. A sample comes ' +
        'with each report; the last 15 minutes are kept.</p>';
    var list = element.querySelector('.usage-list');
    var empty = element.querySelector('.usage-empty');

    // Each service's samples, oldest first, as the Service view keeps them, by name.
    var series = {};
    // The rows of the list, by name: {item, box, swatch, label}.
    var rows = {};
    // Names unticked by hand. A service that comes back later stays unticked, as in Göz.
    var unticked = {};
    var loaded = false;
    var loading = false;
    var waiting = [];
    var hasGpu = false;

    function sampleOf(service, t) {
        return {
            t: t,
            snapshotMs: service.snapshotMs,
            cpuPercent: service.cpuPercent,
            memoryBytes: service.memoryBytes,
            gpuPercent: service.gpuPercent,
            vramBytes: service.vramBytes
        };
    }

    function trim(samples, now) {
        var drop = 0;
        while (drop < samples.length && (samples.length - drop > maxSamples || now - samples[drop].t > keepMs)) {
            drop++;
        }
        if (drop > 0) {
            samples.splice(0, drop);
        }
    }

    // known: snapshot times already kept, by name, to skip; or null.
    function addReport(report, t, known) {
        report.services.forEach(function (service) {
            if (known !== null && known[service.name] && known[service.name][service.snapshotMs]) {
                return;
            }
            var samples = series[service.name];
            if (!samples) {
                samples = series[service.name] = [];
            }
            // The stream sends the newest report again when it opens again.
            var last = samples.length > 0 ? samples[samples.length - 1] : null;
            if (last === null || last.snapshotMs !== service.snapshotMs) {
                samples.push(sampleOf(service, t));
            }
        });
    }

    // The names with a sample in the time shown, sorted, each given its colour in that order.
    function namesInView(since) {
        var names = Object.keys(series).filter(function (name) {
            var samples = series[name];
            return samples.length > 0 && samples[samples.length - 1].t >= since;
        });
        names.sort();
        names.forEach(charts.colorFor);
        return names;
    }

    function isTicked(name) {
        return !Object.prototype.hasOwnProperty.call(unticked, name);
    }

    function setTicked(name, ticked) {
        if (ticked) {
            delete unticked[name];
        } else {
            unticked[name] = true;
        }
    }

    function newRow(name) {
        var item = document.createElement('li');
        var label = item.appendChild(document.createElement('label'));
        var box = label.appendChild(document.createElement('input'));
        box.type = 'checkbox';
        var swatch = label.appendChild(document.createElement('span'));
        swatch.className = 'usage-swatch';
        var text = label.appendChild(document.createElement('span'));
        text.className = 'usage-name';
        text.textContent = name;
        box.addEventListener('change', function () {
            setTicked(name, box.checked);
            draw();
        });
        label.addEventListener('dblclick', function (event) {
            event.preventDefault();
            Object.keys(rows).forEach(function (other) {
                setTicked(other, other === name);
            });
            draw();
        });
        return {item: item, box: box, swatch: swatch, text: text};
    }

    // The list follows the names in view; the names, in their colours, are the graphs' legend.
    function showList(names) {
        Object.keys(rows).forEach(function (name) {
            if (names.indexOf(name) < 0) {
                list.removeChild(rows[name].item);
                delete rows[name];
            }
        });
        names.forEach(function (name, index) {
            var row = rows[name];
            if (!row) {
                row = rows[name] = newRow(name);
            }
            if (list.children[index] !== row.item) {
                list.insertBefore(row.item, list.children[index] || null);
            }
            var ticked = isTicked(name);
            row.box.checked = ticked;
            row.swatch.style.backgroundColor = charts.colorFor(name);
            row.text.style.color = ticked ? charts.colorFor(name) : '';
            row.item.className = ticked ? '' : 'unticked';
        });
        empty.hidden = names.length > 0;
    }

    var spanBox = element.querySelector('.service-spans');
    spans.forEach(function (span) {
        var button = spanBox.appendChild(document.createElement('button'));
        button.type = 'button';
        button.textContent = span.label;
        button.addEventListener('click', function () {
            spanMs = span.ms;
            showSpans();
            draw();
        });
        span.button = button;
    });

    function showSpans() {
        spans.forEach(function (span) {
            var chosen = span.ms === spanMs;
            span.button.className = chosen ? 'chosen' : '';
            span.button.setAttribute('aria-pressed', chosen ? 'true' : 'false');
        });
    }

    element.querySelector('.usage-all').addEventListener('click', function () {
        unticked = {};
        draw();
    });
    element.querySelector('.usage-none').addEventListener('click', function () {
        Object.keys(rows).forEach(function (name) {
            setTicked(name, false);
        });
        draw();
    });

    function frameNow() {
        return charts.frameNow(spanMs, element);
    }

    function lines(names) {
        return names.filter(isTicked).map(function (name) {
            return {name: name, color: charts.colorFor(name), samples: series[name]};
        });
    }

    var graphBox = element.querySelector('.usage-graphs');
    var chartList = charts.metrics.map(function (metric) {
        return charts.addChart(graphBox, metric, metric.gpu ? 'usage-chart usage-gpu' : 'usage-chart',
            function (chart) {
                var frame = frameNow();
                charts.drawChart(chart, frame, lines(namesInView(frame.now - frame.span)));
            });
    });

    function updateGpu(names) {
        hasGpu = names.some(function (name) {
            return series[name].some(function (sample) {
                return sample.gpuPercent !== null || sample.vramBytes !== null;
            });
        });
        var className = hasGpu ? 'view usage usage-has-gpu' : 'view usage';
        if (element.className !== className) {
            element.className = className;
        }
    }

    function draw() {
        if (element.hidden || !loaded) {
            return;
        }
        var frame = frameNow();
        Object.keys(series).forEach(function (name) {
            trim(series[name], frame.now);
            if (series[name].length === 0) {
                delete series[name];
            }
        });
        var names = namesInView(frame.now - frame.span);
        showList(names);
        updateGpu(names);
        var shown = lines(names);
        chartList.forEach(function (chart) {
            if (!chart.metric.gpu || hasGpu) {
                charts.drawChart(chart, frame, shown);
            }
        });
    }

    function take(usage) {
        var arrived = window.performance.now();
        // The reports that came while the history was asked for, but for those it already has.
        var known = {};
        series = {};
        if (usage !== null && usage.services) {
            usage.services.forEach(function (service) {
                known[service.name] = {};
                series[service.name] = service.samples.map(function (sample) {
                    known[service.name][sample.snapshotMs] = true;
                    return sampleOf(sample, arrived - sample.ageMs);
                });
            });
        }
        loading = false;
        loaded = true;
        var reports = waiting;
        waiting = [];
        reports.forEach(function (entry) {
            addReport(entry.report, entry.t, known);
        });
        draw();
    }

    function load() {
        loading = true;
        fetch('api/usage', {credentials: 'same-origin'})
            .then(function (response) {
                return response.ok ? response.json() : null;
            })
            .then(take, function () {
                take(null);
            });
    }

    function show() {
        if (!loaded && !loading) {
            load();
        }
        draw();
    }

    window.Goz.on('report', function (report) {
        var arrived = window.performance.now();
        if (loading) {
            waiting.push({report: report, t: arrived});
            return;
        }
        if (loaded) {
            addReport(report, arrived, null);
            draw();
        }
    });

    // Without reports the graphs still move on, once a second, so that a hole shows.
    window.Goz.on('quiet', draw);

    window.addEventListener('resize', draw);

    showSpans();
    window.Goz.addView({id: 'usage', title: 'Usage', element: element, show: show});
}());
