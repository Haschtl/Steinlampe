import { useState } from 'react';
import { Loader2 } from 'lucide-react';
import { Dialog, DialogContent, DialogDescription, DialogFooter, DialogHeader, DialogTitle } from '@/components/ui/dialog';
import { Button } from '@/components/ui/button';
import { useI18n } from '@/i18n';
import type { ConnectionIssue } from '@/hooks/useBle';

type Props = {
  issue: ConnectionIssue | null;
  /** A connect (or the app's own reconnect) is under way, to this lamp. */
  connectingTo: string | null;
  onRetry: (issue: ConnectionIssue) => void;
  /** Look for (and pair) a lamp anew. */
  onSearch: () => void;
  className?: string;
};

type Help = { title: string; body: string };

/**
 * One line saying why the app isn't connected (or that it's connecting), with the one thing
 * to do about it - in the header and in the connect dialog. Replaces the error pop-ups.
 */
export function ConnectionLine({ issue, connectingTo, onRetry, onSearch, className = '' }: Props) {
  const { t } = useI18n();
  const [help, setHelp] = useState<Help | null>(null);

  if (connectingTo !== null) {
    return (
      <p className={`flex items-center gap-1.5 text-xs text-muted ${className}`}>
        <Loader2 className="h-3 w-3 animate-spin" />
        {t('conn.connecting', 'Connecting to {name}…').replace('{name}', connectingTo || t('conn.theLamp', 'the lamp'))}
      </p>
    );
  }
  if (!issue) return null;

  const name = issue.name || t('conn.lamp', 'The lamp');
  const texts: Record<ConnectionIssue['kind'], string> = {
    unreachable: t('conn.unreachable', "{name} isn't reachable"),
    noAnswer: t('conn.noAnswer', "{name} isn't answering"),
    lost: t('conn.lost', 'Connection to {name} lost'),
    rejected: t('conn.rejected', '{name} refused the connection'),
    untrusted: t('conn.untrusted', "{name} doesn't know this device yet"),
    staleBond: t('conn.staleBond', 'Pairing with {name} is out of date'),
    unsupported: t('conn.unsupported', 'No Bluetooth in this browser'),
    gone: t('conn.gone', '{name} has to be paired again'),
  };
  const trustHelp: Help = {
    title: t('conn.help.trust.title', 'The lamp only lets known devices in'),
    body: t(
      'conn.help.trust.body',
      'A lamp accepts a new phone or computer only in the first minute after it is switched on, or when you confirm it at the lamp. Switch the lamp off and on again and connect right after - or, when the app asks for it, flip the switch on the lamp once.',
    ),
  };
  const helps: Partial<Record<ConnectionIssue['kind'], Help>> = {
    rejected: trustHelp,
    untrusted: trustHelp,
    staleBond: {
      title: t('conn.help.bond.title', 'Pairing out of date'),
      body: t(
        'conn.help.bond.body',
        'The lamp and this device remember different pairing keys - usually after the lamp got new firmware. Remove the lamp in this device\'s Bluetooth settings ("Forget" or "Unpair"), then connect here again.',
      ),
    },
    unsupported: {
      title: t('conn.help.browser.title', 'Bluetooth needs another browser'),
      body: t(
        'conn.help.browser.body',
        'The lamp can be controlled from Chrome or Edge on a computer or an Android phone, and from the Android app. Safari and every browser on iPhone and iPad have no Bluetooth for websites.',
      ),
    },
  };
  const h = helps[issue.kind];
  const action =
    issue.kind === 'gone'
      ? { label: t('conn.pair', 'Pair'), run: onSearch }
      : h
        ? { label: t('conn.whatNow', 'What now?'), run: () => setHelp(h) }
        : { label: t('btn.retry', 'Retry'), run: () => onRetry(issue) };

  return (
    <>
      <p className={`flex flex-wrap items-center gap-x-2 text-xs text-muted ${className}`}>
        <span className="inline-flex items-center gap-1.5">
          <span className="h-1.5 w-1.5 rounded-full bg-red-400" aria-hidden />
          {texts[issue.kind].replace('{name}', name)}
        </span>
        <button type="button" className="font-semibold text-accent hover:underline" onClick={action.run}>
          {action.label}
        </button>
      </p>
      <Dialog open={!!help} onOpenChange={(o) => !o && setHelp(null)}>
        <DialogContent>
          <DialogHeader>
            <DialogTitle>{help?.title}</DialogTitle>
            <DialogDescription>{help?.body}</DialogDescription>
          </DialogHeader>
          <DialogFooter>
            {issue.kind !== 'unsupported' && (
              <Button
                variant="primary"
                onClick={() => {
                  setHelp(null);
                  onRetry(issue);
                }}
              >
                {t('conn.connectAgain', 'Connect again')}
              </Button>
            )}
            <Button variant="ghost" onClick={() => setHelp(null)}>
              {t('btn.close', 'Close')}
            </Button>
          </DialogFooter>
        </DialogContent>
      </Dialog>
    </>
  );
}
