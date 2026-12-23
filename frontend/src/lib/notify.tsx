import { useEffect, useRef, useState, useSyncExternalStore, type ReactNode } from 'react';
import { AnimatePresence, motion } from 'framer-motion';
import { Check } from 'lucide-react';

/**
 * The app's one short-lived message: a single snackbar at the bottom, styled like the rest of
 * the app. Only for things that just happened - a failed action (with a way to retry), a brief
 * confirmation where the button itself can't show it, progress of a download.
 *
 * Not for states (the connection shows itself in the header) and not for things the user has
 * to act on (those get their own dialog or banner). One message at a time: a new one replaces
 * the current one, the same one again only restarts its timer.
 */

type Kind = 'info' | 'error' | 'done';
type Action = { label: string; onClick: () => void };
type Note = {
  id: string;
  kind: Kind;
  text: ReactNode;
  action?: Action;
  /** ms; 0 = stays until dismissed or replaced. */
  duration: number;
  /** 0..1 - shows a thin progress line. */
  progress?: number;
  /** Bumped on every show, so the timer restarts for a repeated message. */
  seq: number;
};
type Opts = { id?: string; action?: Action; duration?: number; progress?: number };

let current: Note | null = null;
let seq = 0;
const listeners = new Set<() => void>();
const emit = () => listeners.forEach((l) => l());

const DURATION: Record<Kind, number> = { done: 2000, info: 5000, error: 7000 };

function show(kind: Kind, text: ReactNode, opts: Opts = {}) {
  const id = opts.id ?? (typeof text === 'string' ? `${kind}:${text}` : `${kind}:${seq + 1}`);
  current = { id, kind, text, action: opts.action, duration: opts.duration ?? DURATION[kind], progress: opts.progress, seq: ++seq };
  emit();
  return id;
}

export const notify = {
  /** Something went wrong; offer `action` (e.g. retry) where there is one. */
  failed: (text: ReactNode, opts?: Opts) => show('error', text, opts),
  info: (text: ReactNode, opts?: Opts) => show('info', text, opts),
  /** A quiet confirmation - only where the control itself can't show it. */
  done: (text: ReactNode, opts?: Opts) => show('done', text, opts),
  /** Changes the message with this id, if it is still showing (e.g. its progress). */
  update(id: string, patch: Partial<Pick<Note, 'text' | 'progress' | 'action'>>) {
    if (current?.id !== id) return;
    current = { ...current, ...patch };
    emit();
  },
  /** Removes the message (only the one with this id, if given). */
  dismiss(id?: string) {
    if (!current || (id && current.id !== id)) return;
    current = null;
    emit();
  },
};

const subscribe = (l: () => void) => {
  listeners.add(l);
  return () => {
    listeners.delete(l);
  };
};

export function Notifier() {
  const note = useSyncExternalStore(subscribe, () => current);
  const timer = useRef<ReturnType<typeof setTimeout> | undefined>(undefined);

  useEffect(() => {
    clearTimeout(timer.current);
    if (note && note.duration > 0) {
      const id = note.id;
      timer.current = setTimeout(() => notify.dismiss(id), note.duration);
    }
    return () => clearTimeout(timer.current);
  }, [note?.id, note?.seq, note?.duration]); // eslint-disable-line react-hooks/exhaustive-deps

  return (
    <div
      className="pointer-events-none fixed inset-x-0 z-[60] flex justify-center px-3"
      style={{ bottom: 'max(1rem, calc(env(safe-area-inset-bottom) + 0.75rem))' }}
      aria-live="polite"
    >
      <AnimatePresence mode="popLayout">
        {note && (
          <motion.div
            key={note.id}
            role={note.kind === 'error' ? 'alert' : 'status'}
            initial={{ opacity: 0, y: 12, scale: 0.97 }}
            animate={{ opacity: 1, y: 0, scale: 1 }}
            exit={{ opacity: 0, y: 8, scale: 0.97 }}
            transition={{ duration: 0.25, ease: 'easeOut' }}
            drag="x"
            dragConstraints={{ left: 0, right: 0 }}
            dragElastic={0.6}
            onDragEnd={(_, info) => {
              if (Math.abs(info.offset.x) > 80) notify.dismiss(note.id);
            }}
            onClick={() => notify.dismiss(note.id)}
            className={`pointer-events-auto relative flex max-w-lg cursor-default items-center gap-3 overflow-hidden border border-border bg-panel text-sm text-text shadow-lg shadow-black/30 backdrop-blur-md ${
              note.kind === 'done' ? 'rounded-full px-4 py-2' : 'w-full rounded-xl px-4 py-3'
            }`}
          >
            {note.kind === 'error' && <span className="h-2 w-2 shrink-0 rounded-full bg-red-400" aria-hidden />}
            {note.kind === 'done' && <Check className="h-4 w-4 shrink-0 text-accent" aria-hidden />}
            <span className="min-w-0 flex-1">{note.text}</span>
            {note.action && (
              <button
                type="button"
                className="shrink-0 font-semibold text-accent hover:underline"
                onClick={(e) => {
                  e.stopPropagation();
                  notify.dismiss(note.id);
                  note.action?.onClick();
                }}
              >
                {note.action.label}
              </button>
            )}
            {note.progress !== undefined && (
              <span
                className="absolute bottom-0 left-0 h-0.5 bg-accent transition-[width] duration-300"
                style={{ width: `${Math.round(note.progress * 100)}%` }}
                aria-hidden
              />
            )}
          </motion.div>
        )}
      </AnimatePresence>
    </div>
  );
}

/** For a button that confirms its own action ("✓ Copied") for a moment. */
export function useFlash(ms = 1500): [boolean, () => void] {
  const [on, setOn] = useState(false);
  const t = useRef<ReturnType<typeof setTimeout> | undefined>(undefined);
  useEffect(() => () => clearTimeout(t.current), []);
  return [
    on,
    () => {
      setOn(true);
      clearTimeout(t.current);
      t.current = setTimeout(() => setOn(false), ms);
    },
  ];
}
