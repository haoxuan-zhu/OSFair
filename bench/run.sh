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
case ${2:-demo} in
    demo) rounds=1; modes=(fair nativecg full); works=(wide) ;;
    external) rounds=4; modes=(full fair baseline nativecg); works=(short wide mix cg4 cg4p) ;;
    ablation) rounds=8; modes=(full proportional no_predict no_pref no_borrow no_serial no_retain baseline); works=(wide mix cg4) ;;
    locality) rounds=6; modes=(full no_local); works=(wide mix cg4) ;;
    *) echo "Usage: bash bench/run.sh [demo|external|ablation|locality]" >&2; exit 2 ;;
esac
if ((rounds > 1)); then
    [[ ${CG_BIN:-} == /* && -x $CG_BIN ]] || { echo "Set CG_BIN to the absolute path of cg.A.x" >&2; exit 2; }
    for mode in "${modes[@]}"; do
        case $mode in fair|nativecg) continue ;; esac
        [[ -r $build/$mode/sched.bpf.o ]] || { echo "Build the variants first." >&2; exit 2; }
    done
fi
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
        cores=8; wait=(-u OMP_WAIT_POLICY)
        case $work in
            wide) sizes=(3 4 6 8) ;;
            short) sizes=(1 2 4 8) ;;
            mix) sizes=(1 4 4 4) ;;
            cg4) sizes=(4 4 4 4) ;;
            cg4p) sizes=(4 4 4 4); wait=(OMP_WAIT_POLICY=PASSIVE) ;;
            *) exit 2 ;;
        esac
        bin=${CG_BIN:-}
        jobs=()
        for i in {0..3}; do
            if ((i)); then jobs+=(::); fi
            width=${sizes[i]}
            if [[ $work == wide || $work == short ]]; then
                events=0; secs=1
                if [[ $work == short ]]; then events=$((350*width)); secs=0; fi
                jobs+=(/usr/bin/sysbench cpu --cpu-max-prime=10000 --threads="$width" --events="$events" --time="$secs" --percentile=99 --rand-seed=1 run)
            elif ((width==1)); then
                jobs+=(/usr/bin/sysbench cpu --cpu-max-prime=10000 --threads=1 --events=1600 --time=0 --percentile=99 --rand-seed=1 run)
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
                full|baseline|proportional|no_predict|no_borrow|no_pref|no_local|no_serial|no_retain) dir=$build/$mode; policy=osfair ;;

                *) exit 2 ;;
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
            for i in {0..3}; do
                width=${sizes[i]}
                if [[ $work == wide || $work == short ]]; then
                    got=$(awk '/total number of events:/{print $NF}' "$tag.$i.log")
                    ((got > 0))
                    if [[ $work == short ]]; then ((got == 350*width)); fi
                    continue
                fi
                if ((width==1)); then grep -Eq 'total number of events:[[:space:]]+1600' "$tag.$i.log"; continue; fi
                grep -Eq 'Verification[[:space:]]*=[[:space:]]*SUCCESSFUL' "$tag.$i.log"
                grep -Eq "Total threads[[:space:]]*=[[:space:]]*$width[[:space:]]*$" "$tag.$i.log"
            done
            printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$r" "$work" "$mode" "$before" "$after" "$cur" "$reject" >> "$out/order.tsv"
            printf '%s %s %-9s ' "$r" "$work" "$mode"
            awk 'NR>1{if ($3>t)t=$3; cpu+=$4+$5; mig+=$8} END{printf "%8.2f ms %5.1f%%  %d moves\n",t,100*cpu/t/8,mig}' "$tag.tsv"
        done
    done
done
echo DONE
