#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
cd "$(dirname "$0")/.."
build=$PWD/build
exe=$build/measure
if [[ ${1:-} != --inside ]]; then
    [[ -x $exe && -r $build/full/sched.bpf.o ]] || { echo "Build the scheduler first." >&2; exit 1; }
    exec systemd-run --quiet --user --scope --collect -p Delegate=cpu bash bench/run.sh --inside "${@}"
fi
suite=${2:-demo}
controls=(full capacity floor combo)
fixed=(6:2:4:4 8:2:4:4:4 8:1:4:4:4 8:2:2:4:4)
case $suite in
    demo) rounds=1; modes=(fair nativecg combo); works=(wide) ;;
    smoke) rounds=1; modes=("${controls[@]}"); works=(8:2:4:4:4) ;;
    fundcheck) rounds=4; modes=("${controls[@]}"); works=("${fixed[@]}" 7:2:4:4:4 8:0:4:4:4:4) ;;
    fundrepeat) rounds=5; modes=(full fair capacity nativecg combo); works=(6:2:4:4 8:2:4:4:4 7:2:4:4:4 8:1:4:4:4 6:1:3:3:3) ;;
    fundwide) rounds=4; modes=(full combo); works=({1..8}:1:2:4:8) ;;
    fundtail) rounds=8; modes=("${controls[@]}"); works=({5..6}:1:2:4:8) ;;
    fundstress) rounds=10; modes=(full combo); works=(8:2:4:4:4 8:1:4:4:4) ;;
    external) rounds=4; modes=(full fair baseline nativecg); works=(short wide mix cg4 cg4p) ;;
    ablation) rounds=8; modes=(full proportional no_predict no_pref no_borrow no_serial no_retain baseline); works=(wide mix cg4) ;;
    locality) rounds=6; modes=(full no_local); works=(wide mix cg4) ;;
    *) echo "Unknown suite: $suite" >&2; exit 2 ;;
esac
case $suite in
    demo|fundwide|fundtail) ;;
    *) [[ ${CG_BIN:-} == /* && -x $CG_BIN ]] || { echo "Set CG_BIN to the absolute path of cg.A.x" >&2; exit 2; } ;;
esac

# Keep the labels in archived data stable. The current default is combo.
policy_dir() {
    case $1 in
        full) echo "$build/previous" ;;
        combo) echo "$build/full" ;;
        *) echo "$build/$1" ;;
    esac
}
for mode in "${modes[@]}"; do
    case $mode in fair|nativecg) continue ;; esac
    [[ -r $(policy_dir "$mode")/sched.bpf.o ]] || { echo "Run make variants first." >&2; exit 2; }
done
sudo -v
root=/sys/fs/cgroup$(cut -d: -f3 /proc/self/cgroup)
[[ $root == */run-*.scope ]]
mkdir "$root"/{launcher,0,1,2,3}
echo $$ > "$root/launcher/cgroup.procs"
echo +cpu > "$root/cgroup.subtree_control"
state=/sys/kernel/sched_ext
[[ $(<"$state/state") == disabled ]]

out=$(mktemp -d "$build/runs.XXXXXXXX")
mkdir "$out/log"
echo "Results in $out"
cat "$root"/[0-3]/cpu.{weight,max} > "$out/cgroup.txt"
printf 'round\twork\tpolicy\tbefore\tafter\tstate\trejected\n' > "$out/order.tsv"
N=${#modes[@]}
for ((r=0;r<rounds;r++)); do
    for ((j=0;j<${#works[@]};j++)); do
        index=$(((j+r)%${#works[@]}))
        work=${works[index]}
        compute=0; cores=8; wait=(-u OMP_WAIT_POLICY)
        case $work in
            wide) sizes=(3 4 6 8) ;;
            short) sizes=(1 2 4 8) ;;
            mix) sizes=(1 4 4 4) ;;
            cg4) sizes=(4 4 4 4) ;;
            cg4p) sizes=(4 4 4 4); wait=(OMP_WAIT_POLICY=PASSIVE) ;;
            *:*) IFS=: read -ra sizes <<< "$work"
                cores=${sizes[0]}
                compute=${sizes[1]}
                if ((compute)); then sizes=("${sizes[@]:1}"); else sizes=("${sizes[@]:2}"); fi ;;
            *) exit 2 ;;
        esac
        cpu_only=false
        case "$suite/$work" in fundwide/*|fundtail/*|*/wide|*/short) cpu_only=true ;; esac
        bin=${CG_BIN:-}
        jobs=()
        for i in "${!sizes[@]}"; do
            if ((i)); then jobs+=(::); fi
            width=${sizes[i]}
            if $cpu_only; then
                events=0; secs=1
                if [[ $work == short ]]; then events=$((350*width)); secs=0; fi
                jobs+=(/usr/bin/sysbench cpu --cpu-max-prime=10000 --threads="$width" --events="$events" --time="$secs" --percentile=99 --rand-seed=1 run)
            elif (( (compute && i==0) || width==1 )); then
                jobs+=(/usr/bin/sysbench cpu --cpu-max-prime=10000 --threads="$width" --events=$((1600*width)) --time=0 --percentile=99 --rand-seed=1 run)
            else
                jobs+=(/usr/bin/env "${wait[@]}" OMP_DYNAMIC=FALSE OMP_PROC_BIND=FALSE OMP_NUM_THREADS="$width" "$bin")
            fi
        done
        for ((k=0;k<N;k++)); do
            shiftby=$((k%2 ? (k+1)/2 : N-k/2))
            mode=${modes[(shiftby+r+index)%N]}
            tag=$out/log/$work.$r.$mode
            dir=$build
            policy=fair
            case $mode in
                fair|nativecg) policy=$mode ;;
                *) dir=$(policy_dir "$mode"); policy=osfair ;;
            esac
            before=$(<"$state/enable_seq")
            rejected=$(<"$state/nr_rejected")
            (cd "$dir" && sudo -n env LC_ALL=C timeout -k 2s 45s "$exe" "$cores" "$policy" "$root" "$tag" "${jobs[@]}") >"$tag.tsv" 2>"$tag.err" || {
                tail -18 "$tag.err"; exit 1; }
            after=$(<"$state/enable_seq")
            reject=$(( $(<"$state/nr_rejected") - rejected ))
            cur=$(<"$state/state")
            [[ $cur == disabled && $reject == 0 ]]
            if [[ $policy == osfair ]]; then ((after == before+1)); else ((after == before)); fi
            for i in "${!sizes[@]}"; do
                width=${sizes[i]}
                if $cpu_only; then
                    got=$(awk '/total number of events:/{print $NF}' "$tag.$i.log")
                    ((got > 0))
                    if [[ $work == short ]]; then ((got == 350*width)); fi
                    continue
                fi
                if (( (compute && i==0) || width==1 )); then
                    got=$(awk '/total number of events:/{print $NF}' "$tag.$i.log")
                    ((got == 1600*width))
                    continue
                fi
                grep -Eq 'Verification[[:space:]]*=[[:space:]]*SUCCESSFUL' "$tag.$i.log"
                grep -Eq "Total threads[[:space:]]*=[[:space:]]*$width[[:space:]]*$" "$tag.$i.log"
            done
            printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$r" "$work" "$mode" "$before" "$after" "$cur" "$reject" >> "$out/order.tsv"
            printf '%s %s %-9s ' "$r" "$work" "$mode"
            awk -v cores="$cores" 'NR>1{if ($3>t)t=$3; cpu+=$4+$5; mig+=$8} END{printf "%8.2f ms %5.1f%%  %d moves\n",t,100*cpu/t/cores,mig}' "$tag.tsv"
        done
    done
done
echo DONE
