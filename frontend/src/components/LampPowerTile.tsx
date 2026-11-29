import { ReactNode, useRef } from 'react';
import { motion } from 'framer-motion';
import { Flashlight, Pause } from 'lucide-react';
import { Trans } from '@/i18n';

type Props = {
  /** Small caption above the On/Off state (e.g. "Lamp" or a mesh lamp's name). */
  title: ReactNode;
  on: boolean;
  /** 1-100. */
  brightness: number;
  onToggle: (next: boolean) => void;
  /** Called continuously while dragging - throttle on the caller's side. */
  onBrightness: (pct: number) => void;
  /** Pattern chip text; the chip is hidden when this is null/undefined. */
  patternText?: string | null;
  onPatternClick?: () => void;
  /** Opacity of the glow while on (0-1), e.g. the simulated pattern energy. */
  glow?: number;
};

const DRAG_THRESHOLD_PX = 4;

// The power switch and the brightness slider are the same control: a horizontal
// fill that tracks brightness, tapped to toggle power and dragged to set the level.
// Pointer handlers (not onClick) so a drag can be told apart from a tap - a plain
// click handler can't see the movement in between down and up.
// Shared by the connected lamp (LampPowerCard) and every mesh lamp (MeshLampsCard).
export function LampPowerTile({ title, on, brightness, onToggle, onBrightness, patternText, onPatternClick, glow = 1 }: Props) {
  const sliderRef = useRef<HTMLButtonElement | null>(null);
  const dragRef = useRef<{ moved: boolean; startX: number } | null>(null);

  const brightnessFromClientX = (clientX: number) => {
    const el = sliderRef.current;
    if (!el) return brightness;
    const rect = el.getBoundingClientRect();
    const pct = (clientX - rect.left) / rect.width;
    return Math.min(100, Math.max(1, Math.round(pct * 100)));
  };

  const handlePointerDown = (e: React.PointerEvent<HTMLButtonElement>) => {
    sliderRef.current?.setPointerCapture(e.pointerId);
    dragRef.current = { moved: false, startX: e.clientX };
  };

  const handlePointerMove = (e: React.PointerEvent<HTMLButtonElement>) => {
    const drag = dragRef.current;
    if (!drag) return;
    if (!drag.moved && Math.abs(e.clientX - drag.startX) > DRAG_THRESHOLD_PX) drag.moved = true;
    if (drag.moved) onBrightness(brightnessFromClientX(e.clientX));
  };

  const endDrag = () => {
    const drag = dragRef.current;
    dragRef.current = null;
    if (drag && !drag.moved) onToggle(!on);
  };

  const pct = Math.round(brightness);

  return (
    <motion.button
      type="button"
      ref={sliderRef}
      onPointerDown={handlePointerDown}
      onPointerMove={handlePointerMove}
      onPointerUp={endDrag}
      onPointerCancel={endDrag}
      className="relative flex w-full items-center justify-between overflow-hidden rounded-2xl border border-accent/50 px-6 py-6 text-left text-lg font-semibold shadow-[0_15px_40px_rgba(0,0,0,0.35)] focus:outline-none focus:ring-2 focus:ring-accent focus:ring-offset-2"
      style={{ touchAction: 'none' }}
      animate={{
        scale: on ? 1.01 : 1,
        boxShadow: on
          ? '0 0 30px rgba(255,200,120,0.35), 0 15px 50px rgba(0,0,0,0.35)'
          : '0 10px 25px rgba(0,0,0,0.3)',
      }}
    >
      {/* Dark track - the "unfilled" rest of the brightness range. */}
      <div className="absolute inset-0 bg-[linear-gradient(120deg,rgba(40,50,70,0.7),rgba(20,24,36,0.8))]" />
      {/* Brightness fill: grows left-to-right with the level, dim while off so the
          level stays visible (tapping turns the lamp back on at this same level). */}
      <motion.div
        className="absolute inset-y-0 left-0"
        initial={false}
        animate={{ width: `${pct}%` }}
        transition={dragRef.current ? { duration: 0 } : { type: 'spring', stiffness: 260, damping: 30 }}
        style={{
          background: on
            ? 'linear-gradient(135deg, rgba(255,214,134,0.9), rgba(255,140,90,0.75))'
            : 'rgba(255,255,255,0.08)',
        }}
      />
      <motion.div
        className="absolute -inset-10 opacity-40"
        initial={{ rotate: 0 }}
        animate={{ rotate: on ? 12 : -8 }}
        transition={{ duration: 1.4, ease: 'easeInOut' }}
        style={{
          background: on
            ? 'radial-gradient(45% 35% at 50% 50%, rgba(var(--accent-rgb),0.4), transparent 60%)'
            : 'radial-gradient(45% 35% at 50% 50%, rgba(var(--accent-rgb),0.2), transparent 60%)',
          filter: 'blur(45px)',
          opacity: on ? glow : 0.35,
        }}
      />
      <div className="relative z-10 flex min-w-0 items-center gap-3 text-shadow">
        {on ? (
          <Pause className="h-6 w-6 shrink-0 text-amber-200 drop-shadow" />
        ) : (
          <Flashlight className="h-6 w-6 shrink-0 text-sky-200 drop-shadow" />
        )}
        <div className="flex min-w-0 flex-col leading-tight">
          <span className="truncate text-base text-muted">{title}</span>
          <span className="text-2xl tracking-wide">
            {on ? <Trans k="btn.on">On</Trans> : <Trans k="btn.off">Off</Trans>}
          </span>
        </div>
      </div>
      <div className="relative z-10 flex shrink-0 items-center gap-3">
        <span className="rounded-full bg-black/30 px-3 py-1 text-sm text-amber-100 shadow-inner">{pct}%</span>
        {patternText && (
          <button
            type="button"
            onPointerDown={(e) => e.stopPropagation()}
            onClick={(e) => {
              e.stopPropagation();
              onPatternClick?.();
            }}
            className="rounded-full bg-amber-300/25 px-3 py-1 text-sm text-amber-50 shadow-inner underline decoration-amber-100/70 decoration-dotted"
          >
            {patternText}
          </button>
        )}
      </div>
    </motion.button>
  );
}
