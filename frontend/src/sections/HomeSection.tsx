import { useState } from 'react';
import { LampPowerCard } from '@/cards/LampPowerCard';
import { MeshLampsCard } from '@/cards/MeshLampsCard';
import { ProfileSlotsCard } from '@/cards/ProfileSlotsCard';
import { RampCard } from '@/cards/RampCard';
import { useStatusGroupFetch } from '@/hooks/useStatusGroupFetch';

export function HomeSection() {
  const [profileSlot, setProfileSlot] = useState('1');
  // MeshLampsCard needs mesh_net/mesh_role/mesh_nodes (MESHSTATUS|), which
  // aren't part of the general status payload.
  useStatusGroupFetch('mesh');
  return (
    <div className="space-y-4">
      <ProfileSlotsCard profileSlot={profileSlot} setProfileSlot={setProfileSlot} />
      <LampPowerCard />
      <MeshLampsCard />
      <RampCard />
    </div>
  );
}
