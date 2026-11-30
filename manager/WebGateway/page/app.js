// The page's frame: the name of who uses it, the views, and the one stream of events they share.
// Written for Firefox 75, the browser Ubuntu 20.04 was released with: nothing newer than that is used.
// Each view is a file of its own that calls Goz.addView and Goz.on; this file starts everything once the page loads.
(function () {
    'use strict';

    var userKey = 'tepegoz.user';
    var userHeader = 'X-Tepegoz-User';
    // As the server allows: bytes of UTF-8.
    var maxUserBytes = 64;
    var controlCharacter = /[\u0000-\u001f\u007f-\u009f]/;

    var views = [];
    var listeners = {};
    var user = '';

    var summary = document.getElementById('summary');
    var notice = document.getElementById('notice');
    var nav = document.getElementById('views');
    var main = document.getElementById('main');
    var userBox = document.getElementById('user');
    var userName = document.getElementById('user-name');
    var nameBox = document.getElementById('name-box');
    var nameForm = document.getElementById('name-form');
    var nameInput = document.getElementById('name-input');
    var nameProblem = document.getElementById('name-problem');
    var nameCancel = document.getElementById('name-cancel');

    // Browser storage can be missing or refused; the name then lasts as long as the page.
    function storedUser() {
        try {
            return window.localStorage.getItem(userKey) || '';
        } catch (e) {
            return '';
        }
    }

    function storeUser(name) {
        try {
            window.localStorage.setItem(userKey, name);
        } catch (e) {
            // Kept for this page only.
        }
    }

    function setText(element, text) {
        if (element.textContent !== text) {
            element.textContent = text;
        }
    }

    function nameProblemText(name) {
        if (name === '') {
            return 'Give your name.';
        }
        if (new TextEncoder().encode(name).length > maxUserBytes) {
            return 'That name is too long.';
        }
        if (controlCharacter.test(name)) {
            return 'That name has a character that cannot be shown.';
        }
        return '';
    }

    function setUser(name) {
        user = name;
        storeUser(name);
        setText(userName, name);
        userBox.hidden = false;
    }

    function askName() {
        nameInput.value = user;
        nameProblem.hidden = true;
        nameCancel.hidden = user === '';
        nameBox.hidden = false;
        nameInput.focus();
    }

    nameForm.addEventListener('submit', function (event) {
        event.preventDefault();
        var name = nameInput.value.trim();
        var problem = nameProblemText(name);
        if (problem !== '') {
            setText(nameProblem, problem);
            nameProblem.hidden = false;
            return;
        }
        setUser(name);
        nameBox.hidden = true;
    });

    nameCancel.addEventListener('click', function () {
        nameBox.hidden = true;
    });

    document.getElementById('user-change').addEventListener('click', askName);

    // The hash names a view, and after a '/' what that view shows, such as #service/NAME.
    function showView(hash) {
        var slash = hash.indexOf('/');
        var id = slash < 0 ? hash : hash.slice(0, slash);
        var chosen = null;
        views.forEach(function (view) {
            if (view.id === id) {
                chosen = view;
            }
        });
        if (chosen === null) {
            chosen = views[0];
        }
        views.forEach(function (view) {
            var shown = view === chosen;
            view.element.hidden = !shown;
            view.tab.className = shown ? 'view-tab current' : 'view-tab';
            view.tab.setAttribute('aria-current', shown ? 'page' : 'false');
        });
        if (chosen.show) {
            chosen.show(chosen.id === id && slash >= 0 ? hash.slice(slash + 1) : '');
        }
    }

    function showNotice(text) {
        setText(notice, text);
        notice.hidden = text === '';
        document.body.className = text === '' ? '' : 'stale';
    }

    function connect() {
        var source = new EventSource('api/events');
        Object.keys(listeners).forEach(function (name) {
            source.addEventListener(name, function (event) {
                var data = JSON.parse(event.data);
                listeners[name].forEach(function (handler) {
                    handler(data);
                });
            });
        });
        // The browser opens the stream again by itself; until then the page says why nothing changes.
        source.onerror = function () {
            showNotice('No answer from this page\'s server');
        };
    }

    window.Goz = {
        // A view: {id, title, element}. It is shown when its tab is chosen; the first one at the start.
        // A view may also have show(rest), called each time it is shown with what follows "#id/" in the address,
        // still percent-encoded, or ''.
        addView: function (view) {
            views.push(view);
        },

        // Calls handler with the data of each stream event of this name, read as JSON.
        on: function (name, handler) {
            if (!listeners[name]) {
                listeners[name] = [];
            }
            listeners[name].push(handler);
        },

        user: function () {
            return user;
        },

        setSummary: function (text) {
            setText(summary, text);
        },

        showNotice: showNotice,

        // Sends a request that changes something, with the name of who asks. Resolves to
        // {ok, status, data}, where data is the answer read as JSON, or null.
        send: function (method, url, body) {
            var headers = {};
            headers[userHeader] = encodeURIComponent(user);
            var options = {method: method, headers: headers, credentials: 'same-origin'};
            if (body !== undefined) {
                headers['Content-Type'] = 'application/json';
                options.body = JSON.stringify(body);
            }
            return fetch(url, options).then(function (response) {
                return response.text().then(function (text) {
                    var data = null;
                    try {
                        data = JSON.parse(text);
                    } catch (e) {
                        data = null;
                    }
                    return {ok: response.ok, status: response.status, data: data, text: text};
                });
            }, function () {
                return {ok: false, status: 0, data: null, text: 'No answer from this page\'s server'};
            });
        }
    };

    // Without a report for this long the page says so, as tepegoz status does.
    var staleAfterMs = 5000;

    // While no service runs, the eye in the header sleeps, and wakes as soon as one starts. The closed eye is
    // goz-asleep.svg, beside Göz's mark.
    var mark = document.querySelector('.mark');
    var asleep = false;

    function showSleep(report) {
        var sleeping = !report.services.some(function (service) {
            return service.alive;
        });
        if (sleeping === asleep) {
            return;
        }
        asleep = sleeping;
        mark.src = sleeping ? 'goz-asleep.svg' : 'goz.svg';
        mark.title = sleeping ? 'No service runs, so Tepegöz sleeps.' : '';
    }

    window.Goz.on('report', function (report) {
        showNotice('');
        showSleep(report);
    });

    window.Goz.on('quiet', function (data) {
        if (data.sinceMs === null) {
            showNotice('No report from the manager yet');
        } else if (data.sinceMs >= staleAfterMs) {
            showNotice('No report for ' + Math.floor(data.sinceMs / 1000) + 's');
        }
    });

    window.addEventListener('load', function () {
        views.forEach(function (view) {
            var tab = document.createElement('button');
            tab.type = 'button';
            tab.textContent = view.title;
            tab.addEventListener('click', function () {
                window.location.hash = view.id;
            });
            view.tab = tab;
            nav.appendChild(tab);
            main.appendChild(view.element);
        });
        window.addEventListener('hashchange', function () {
            showView(window.location.hash.slice(1));
        });
        showView(window.location.hash.slice(1));

        var known = storedUser();
        if (nameProblemText(known) === '') {
            setUser(known);
        } else {
            askName();
        }

        connect();
    });
}());
