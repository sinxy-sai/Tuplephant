require_relative 'sql_helper'
require 'zlib'

describe 'v1 on-disk compatibility and verification' do
  include SqlHelper

  def verify
    Open3.capture3('./tuplephant','--check',@file)
  end

  it 'opens a real v0.2 snapshot and upgrades it on the first write' do
    # 3bd3706, CREATE TABLE t(id INT PRIMARY KEY,v TEXT); INSERT INTO t VALUES(1,'ok'),(2,'hello');
    packed = 'eNrt3D0KwjAUAOBYuxecPIYFTyCuHsDFSUFRcBEX7+ZVPIOuIrH1jw6CBRct3wfNy/BI4W15CRkNB3kSQrjEGIsQWuHuGQEAAIDmKff9m5q5ySN/Mf24aqtuP2Fb668AAADAt069/WQ0HORpMT/HGOv0BJLKpycAAO+1lQAA+HHJKx6yY5YVY0dRAAAA4L+3+fPZarW+zZ6H9Ovl7cyiTEjVCQAAABotDdW7AN4JBAAAgKYa7/rdK0aDFuw='
    old = Zlib::Inflate.inflate(packed.unpack1('m0'))
    File.binwrite(@file,old)
    expect(verify.last).to be_success
    expect(execute('SELECT v FROM t WHERE id=1;')).to include('ok')
    expect(File.binread(@file)).to eq(old)
    execute("UPDATE t SET id=3 WHERE id=1; ALTER TABLE t ADD cost REAL DEFAULT 2.5;")
    expect(File.binread(@file,4,old.size)).to eq('MDB3')
    expect(verify.last).to be_success
    expect(execute('SELECT * FROM t WHERE id=3;')).to include('3 | ok | 2.5')
    execute("INSERT INTO t(id) VALUES (3);", error: 'duplicate key')
    expect(Open3.capture3('./tuplephant','--checkpoint',@file).last).to be_success
    expect(File.binread(@file,4)).to eq('MDB3')
    expect(verify.last).to be_success
  end

  it 'detects structural corruption even if all frame checksums match' do
    execute("BEGIN; CREATE TABLE t(id INT PRIMARY KEY); INSERT INTO t VALUES (1),(2); COMMIT;")
    expect(verify.first).to include('1 tables, 2 rows, 1 indexes, 4 pages')
    bytes = File.binread(@file)
    # Root logical page 2, header + first 16-byte branch + second branch.
    offset = 12 + 4100*2 + 4 + 16
    bytes[offset+16,8] = bytes[offset,8]
    bytes[-4,4] = [Zlib.crc32(bytes[0...-4])].pack('V')
    File.binwrite(@file,bytes)
    _, err, status = verify
    expect(status).not_to be_success
    expect(err).to include('duplicate index reference')
    expect(File.binread(@file)).to eq(bytes)
  end

  it 'flags a torn tail without trimming it and verifies the next recovered commit' do
    execute("CREATE TABLE t(id INT);")
    File.open(@file,'ab') { |f| f.write('MDB2') }
    expect(verify[1]).to include('incomplete tail')
    execute('INSERT INTO t VALUES (1);')
    expect(verify.last).to be_success
  end
end
