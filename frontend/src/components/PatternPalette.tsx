import { useEffect, useMemo, useRef, useState } from 'react';
import { motion } from 'framer-motion';
import { Bookmark, Check } from 'lucide-react';
import { Dialog, DialogContent, DialogHeader, DialogTitle } from '@/components/ui/dialog';
import { Collapsible } from '@/components/ui/collapsible';
import { PatternPreviewGraph } from '@/components/PatternPreviewGraph';
import { useConnection } from '@/context/connection';
import { patternGroups, patternLabel, patternLabels } from '@/data/patterns';
import { PROFILE_SLOTS } from '@/data/profiles';
import { getPatternBrightness } from '@/lib/patternSim';
import { useI18n } from '@/i18n';

const UPDATE_INTERVAL = 50;

type PaletteOption = { idx: number; label: string; kind: 'pattern' | 'profile' };

type Props = {
  open: boolean;
  setOpen: (v: boolean) => void;
  /** Multi-select mode: tapping a tile toggles it instead of applying it and closing. */
  multi?: boolean;
  selected?: number[];
  onToggle?: (idx: number) => void;
  /** Appends PROFILE_SLOTS synthetic entries (idx continues past the real pattern count) as their own group. */
  includeProfiles?: boolean;
  /** Single-select mode: called with the picked pattern instead of sending
   * `mode <n>` to the connected lamp (e.g. to target a mesh lamp). */
  onSelect?: (idx: number) => void;
};

export function PatternPalette({ open, setOpen, multi = false, selected = [], onToggle, includeProfiles = false, onSelect }: Props) {
  const { sendCmd, status } = useConnection();
  const { t } = useI18n();
  const [tick, setTick] = useState(0);
  const energyCache = useRef<Record<string, number>>({});
  const [patternAnchor, setPatternAnchor] = useState(0);

  // Previews only animate while the dialog is open - this component is
  // mounted (closed) on several cards at once.
  useEffect(() => {
    if (!open) return;
    let raf: number;
    let last = 0;
    const loop = (t: number) => {
      if (t - last > UPDATE_INTERVAL) {
        setTick(t);
        last = t;
      }
      raf = requestAnimationFrame(loop);
    };
    raf = requestAnimationFrame(loop);
    return () => cancelAnimationFrame(raf);
  }, [open]);

  useEffect(() => {
    if (typeof status.patternElapsedMs === 'number') {
      setPatternAnchor(performance.now() - status.patternElapsedMs);
    }
  }, [status.patternElapsedMs, status.currentPattern]);

  const patternCount = status.patternCount || patternLabels.length;

  const patternOptions: PaletteOption[] = useMemo(() => {
    const base: PaletteOption[] = Array.from({ length: patternCount }, (_, i) => ({
      idx: i + 1,
      label: patternLabel(i + 1),
      kind: 'pattern',
    }));
    if (!includeProfiles) return base;
    const profiles: PaletteOption[] = Array.from({ length: PROFILE_SLOTS }, (_, i) => ({
      idx: patternCount + i + 1,
      label: `${t('label.profile', 'Profile')} ${i + 1}`,
      kind: 'profile',
    }));
    return [...base, ...profiles];
  }, [patternCount, includeProfiles, t]);

  const groupedOptions = useMemo(() => {
    const groups = patternGroups
      .map((g) => ({ title: g.title, items: patternOptions.filter((p) => p.kind === 'pattern' && g.indices.includes(p.idx)) }))
      .filter((g) => g.items.length > 0);
    const profileItems = patternOptions.filter((p) => p.kind === 'profile');
    if (profileItems.length > 0) groups.push({ title: t('title.profiles', 'Profiles'), items: profileItems });
    return groups;
  }, [patternOptions, t]);

  const patternPreview = (idx: number) => {
    const baseColors = [
      ['#5be6ff', '#0f172a'],
      ['#f59e0b', '#7c2d12'],
      ['#a855f7', '#0f172a'],
      ['#34d399', '#0f172a'],
      ['#f97316', '#7c1d1d'],
      ['#22d3ee', '#0ea5e9'],
      ['#ef4444', '#111827'],
      ['#5be6ff', '#0b1221'],
    ];
    const palette = baseColors[(idx - 1) % baseColors.length];
    return { base: palette[0], base2: palette[1], accent: palette[0] };
  };

  const handleTileClick = (idx: number) => {
    if (multi) {
      onToggle?.(idx);
      return;
    }
    if (onSelect) onSelect(idx);
    else sendCmd(`mode ${idx}`);
    setOpen(false);
  };

  return (
    <Dialog open={open} onOpenChange={setOpen}>
      <DialogContent className="max-w-4xl">
        <DialogHeader>
          <DialogTitle>Pattern Palette</DialogTitle>
        </DialogHeader>
        <div className="max-h-[70vh] space-y-2 overflow-y-auto">
          {groupedOptions.map((group) => (
            <Collapsible key={group.title} title={group.title}>
              <div className="grid grid-cols-2 gap-2 sm:grid-cols-2 lg:grid-cols-3">
                {group.items.map((p) => {
                  const isSelected = multi && selected.includes(p.idx);
                  if (p.kind === 'profile') {
                    return (
                      <button
                        key={p.idx}
                        type="button"
                        onClick={() => handleTileClick(p.idx)}
                        className={`relative flex min-h-[84px] flex-col items-center justify-center gap-1.5 overflow-hidden rounded-xl border p-2.5 text-center shadow-lg transition-transform hover:-translate-y-1 focus:outline-none focus:ring-2 focus:ring-accent ${
                          isSelected ? 'border-accent bg-accent/15' : 'border-border/70 bg-panel/70'
                        }`}
                      >
                        {isSelected && (
                          <div className="absolute right-1.5 top-1.5 rounded-full bg-accent p-0.5 text-black">
                            <Check className="h-3 w-3" />
                          </div>
                        )}
                        <Bookmark className="h-5 w-5 text-muted" />
                        <div className="truncate text-sm font-semibold text-text">{p.label}</div>
                      </button>
                    );
                  }
                  const bg = patternPreview(p.idx);
                  const speed = status.patternSpeed ?? 1;
                  const fade = status.patternFade && status.patternFade > 0 ? status.patternFade : 0;
                  const simMs = Math.max(0, tick - patternAnchor);
                  const raw = getPatternBrightness(p.idx, simMs * speed);
                  const key = `p${p.idx}`;
                  const prev = energyCache.current[key] ?? raw;
                  const alpha = fade ? Math.min(1, UPDATE_INTERVAL / (400 * fade)) : 1;
                  const energy = prev + (raw - prev) * alpha;
                  energyCache.current[key] = energy;
                  return (
                    <button
                      key={p.idx}
                      type="button"
                      onClick={() => handleTileClick(p.idx)}
                      className={`relative min-h-[96px] overflow-hidden rounded-xl border p-2.5 text-left shadow-lg transition-transform hover:-translate-y-1 focus:outline-none focus:ring-2 focus:ring-accent ${
                        isSelected ? 'border-accent' : 'border-border/70'
                      }`}
                    >
                      <motion.div
                        className="absolute inset-0"
                        style={{ background: `linear-gradient(135deg, ${bg.base}, ${bg.base2})`, opacity: energy }}
                      />
                      <motion.div
                        className="absolute inset-0"
                        style={{ background: `radial-gradient(circle at 30% 30%, ${bg.accent}44, transparent 50%)`, opacity: energy }}
                      />
                      <div className="absolute inset-0 bg-black/20 backdrop-blur-[2px]" />
                      {/* One cycle of the raw pattern shape, independent of the live speed/margin/fade settings - this is about what the pattern itself looks like, not what it's currently configured to. */}
                      <PatternPreviewGraph pattern={p.idx} speed={1} marginLow={0} marginHigh={1} invert={false} fade={0} className="absolute inset-0 h-full w-full opacity-60" />
                      {isSelected && (
                        <div className="absolute right-1.5 top-1.5 z-10 rounded-full bg-accent p-0.5 text-black">
                          <Check className="h-3 w-3" />
                        </div>
                      )}
                      <div className="relative flex items-center justify-between">
                        <div className="h-7 w-7 rounded-full bg-white/10 shadow-inner" />
                      </div>
                      <div className="absolute inset-x-0 bottom-0 bg-black/40 px-2 py-1.5 backdrop-blur-sm">
                        <div className="text-[10px] uppercase tracking-wide text-muted">Mode {p.idx}</div>
                        <div className="truncate text-sm font-semibold text-text drop-shadow-sm">{p.label}</div>
                      </div>
                    </button>
                  );
                })}
              </div>
            </Collapsible>
          ))}
        </div>
      </DialogContent>
    </Dialog>
  );
}
