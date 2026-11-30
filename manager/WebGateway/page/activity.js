// The Activity view: who did what through this page, newest first, as the server recorded it.
// Written for Firefox 75.
(function () {
    'use strict';

    // As many as the server keeps.
    var maxShown = 200;

    var element = document.createElement('section');
    element.className = 'view activity';
    element.innerHTML =
        '<p class="note">Everything done through this page: services started, stopped, restarted, registered, ' +
        'changed or removed, and recordings started or stopped, each with the name given. ' +
        'The names are not checked.</p>' +
        '<div class="scroll"><table><thead><tr>' +
        '<th scope="col">Time</th><th scope="col">Name</th><th scope="col">Action</th>' +
        '<th scope="col">Outcome</th><th scope="col">From</th>' +
        '</tr></thead><tbody></tbody></table></div>' +
        '<p class="empty-list">Nothing has been done through this page yet.</p>';
    var body = element.querySelector('tbody');
    var emptyList = element.querySelector('.empty-list');
    var lastSequence = 0;

    function timeText(ms) {
        var time = new Date(ms);
        return time.toLocaleDateString() + ' ' + time.toLocaleTimeString();
    }

    function addAction(action) {
        var row = document.createElement('tr');
        [timeText(action.timeMs), action.user, action.what, action.outcome, action.address]
            .forEach(function (text, index) {
                var cell = row.appendChild(document.createElement('td'));
                cell.textContent = text;
                if (index === 1) {
                    cell.className = 'name';
                }
            });
        body.insertBefore(row, body.firstChild);
        while (body.children.length > maxShown) {
            body.removeChild(body.lastChild);
        }
    }

    // A stream opened again sends every kept action again: the ones already shown are left out. A server that
    // started again counts from 1, so its list replaces the one shown.
    window.Goz.on('actions', function (actions) {
        if (actions.length > 0 && actions[actions.length - 1].sequence < lastSequence) {
            while (body.firstChild) {
                body.removeChild(body.firstChild);
            }
            lastSequence = 0;
        }
        actions.forEach(function (action) {
            if (action.sequence > lastSequence) {
                addAction(action);
                lastSequence = action.sequence;
            }
        });
        emptyList.hidden = body.children.length > 0;
    });

    window.Goz.addView({id: 'activity', title: 'Activity', element: element});
}());
