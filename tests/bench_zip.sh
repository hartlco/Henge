# Shared by the streaming and everyday benchmarks. Run in their scratch directory.
prepare_zip() {
    awk -v n="$1" 'BEGIN {
        for (i=0;i<n;i++)
            printf "%06d %d %d /group-%03d/quarter-%d/records.md project notes from this afternoon server status 200 length %d\n",i,i%321,i*91%301,i%125,i%4,i*117%33121
    }' > assets/index.txt
    du -sk assets
    ditto -c -k assets baseline.zip
    ditto -x -k baseline.zip baseline
    diff -qr assets baseline
}

time_zip() {
    rm -rf expanded archive.zip
    echo create
    { time ditto -c -k assets archive.zip; } 2>&1
    echo extract
    { time ditto -x -k archive.zip expanded; } 2>&1
    diff -qr assets expanded
}
