"""Strict no-load HIL acceptance and bounded cleanup; no hardware on import."""
import time


def safe_idle(state):
    return (state.get('state') in ('READY', 'IDLE')
            and state.get('fault') == 'NONE'
            and state.get('heaterOn') is False
            and state.get('heaterPermille') == 0
            and state.get('fanDemandPermille') == 0
            and state.get('fanAppliedPermille') == 0
            and state.get('logActive') is False
            and state.get('logCriticalPending') is False)


def verified_stop(send_stop, read_state, *, attempts=3, sleep=time.sleep,
                  clock=time.monotonic, deadline_seconds=60):
    """ACK is not output evidence. Retry ambiguous STOP, preserve every failure."""
    evidence = {'attempts': [], 'verified': False}
    deadline = clock() + deadline_seconds
    for attempt in range(attempts):
        if clock() >= deadline:
            evidence['deadlineExceeded'] = True
            return evidence
        event: dict = {'attempt': attempt + 1}
        evidence['attempts'].append(event)
        try:
            reply = send_stop()
            event['reply'] = reply
            if not reply.get('accepted'):
                raise RuntimeError('STOP not accepted')
        except Exception as error:
            event['sendError'] = str(error)
        for _ in range(15):
            if clock() >= deadline:
                evidence['deadlineExceeded'] = True
                return evidence
            try:
                state = read_state()
                event['lastState'] = state
                if safe_idle(state):
                    second = read_state()
                    event['confirmation'] = second
                    if safe_idle(second) and second['deviceTimeMs'] >= state['deviceTimeMs']:
                        evidence['verified'] = True
                        return evidence
            except Exception as error:
                event.setdefault('readErrors', []).append(str(error))
            sleep(2)
    return evidence


def acceptance_failures(result):
    """Transport recovery must never turn a failed run into a clean acceptance."""
    failures = []
    if not result.get('completed'):
        failures.append('recipe did not complete')
    if result.get('transportErrors'):
        failures.append('transport errors occurred')
    if result.get('pageErrors'):
        failures.append('browser JavaScript errors occurred')
    if result.get('error') or result.get('stopError'):
        failures.append('harness or STOP failed')
    reloads = result.get('reloads', [])
    if len(reloads) != 2 or not all(r.get('passed') for r in reloads):
        failures.append('both reload checks not passed')
    if any(r.get('screenshotError') for r in reloads):
        failures.append('visual capture incomplete')
    if not safe_idle(result.get('finalState', {})):
        failures.append('safe terminal state not verified')
    cleanup = result.get('cleanup')
    if cleanup is not None:
        if cleanup.get('verified') is not True:
            failures.append('cleanup not verified')
        if any(a.get('sendError') or a.get('readErrors') for a in cleanup.get('attempts', [])):
            failures.append('cleanup transport errors occurred')
    if not result.get('journalVerified'):
        failures.append('full journal not verified')
    return failures
