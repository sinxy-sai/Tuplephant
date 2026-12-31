require_relative 'sql_helper'

describe 'checkpoint' do
  include SqlHelper
  def compact
    Open3.capture3('./tuplephant','--checkpoint',@file)
  end

  it 'keeps the latest committed image, trims free pages and fences stale writers' do
    execute('CREATE TABLE t(id INT PRIMARY KEY, v INT); INSERT INTO t VALUES (1,0);')
    execute('CREATE TABLE x(a INT); INSERT INTO x VALUES (1); DROP TABLE x; UPDATE t SET v=2;')
    File.open(@file,'ab') { |f| f.write("MDB1") }
    File.chmod(0640,@file)
    session do |input, output, _|
      input.puts 'BEGIN; UPDATE t SET v=3;'
      expect(output.gets).to eq("BEGIN\n")
      expect(output.gets).to eq("UPDATE 1\n")
      _, err, status = compact
      expect(status).to be_success, err
      expect(File.stat(@file).mode & 0777).to eq(0640)
      expect(File.size(@file)).to eq(16 + 4100*4)
      input.puts 'COMMIT;'
      expect(output.gets).to include('reconnect')
    end
    expect(execute('SELECT v FROM t WHERE id=1;')).to include('2')
    execute('INSERT INTO t VALUES (2,4);')
    expect(compact.last).to be_success
    expect(execute('SELECT SUM(v) FROM t;')).to include('6')
  end

  it 'refuses hard links and damaged frames without changing their contents' do
    execute('CREATE TABLE t(x INT);')
    copy = File.binread(@file)
    File.link(@file, @file+'.other')
    expect(compact.last).not_to be_success
    expect(File.binread(@file)).to eq(copy)
    File.unlink(@file+'.other')
    copy.setbyte(82,copy.getbyte(82)^1)
    File.binwrite(@file,copy)
    expect(compact.last).not_to be_success
    expect(File.binread(@file)).to eq(copy)
  end
end
