require_relative 'sql_helper'

describe 'compact backup' do
  include SqlHelper

  it 'reads a committed snapshot while another session has pending changes' do
    execute('CREATE TABLE t (id INT PRIMARY KEY, name TEXT); CREATE INDEX names ON t(name);')
    execute("INSERT INTO t VALUES (1,'Alice'), (2,'Bob');")
    4.times { execute('UPDATE t SET id=id+1;') }
    dest = @file + '.backup'
    session do |input, output, _|
      input.puts 'BEGIN; DELETE FROM t;'
      expect(output.gets).to eq("BEGIN\n")
      expect(output.gets).to eq("DELETE 2\n")
      _, error, status = Open3.capture3('./tuplephant', '--backup', @file, dest)
      expect(status).to be_success, error
      expect(File.size(dest)).to be < File.size(@file)
      input.puts 'COMMIT;'
      expect(output.gets).to eq("COMMIT\n")
    end
    expect(execute('SELECT COUNT(*) FROM t;')).to include('0')
    @file = dest
    expect(execute("SELECT id FROM t WHERE name='Alice';")).to eq(['id','5','SELECT 1'])
    execute("INSERT INTO t VALUES (5,'dup');", error: 'duplicate')
    execute("UPDATE t SET name='Eve' WHERE id=6;")
    expect(execute("SELECT id FROM t WHERE name='Eve';")).to include('6')
  end

  it 'never overwrites the destination or publishes a corrupt snapshot' do
    execute('CREATE TABLE t(x INT);')
    dest = @file + '.backup'
    File.write(dest, 'keep')
    _, _, status = Open3.capture3('./tuplephant', '--backup', @file, dest)
    expect(status).not_to be_success
    expect(File.read(dest)).to eq('keep')
    bytes = File.binread(@file)
    bytes.setbyte(98, bytes.getbyte(98) ^ 1)
    File.binwrite(@file, bytes)
    _, error, status = Open3.capture3('./tuplephant', '--backup', @file, dest + '.other')
    expect(status).not_to be_success
    expect(error).to include('checksum')
    expect(Dir.children(File.dirname(@file)).sort).to eq(%w[sql.db sql.db.backup])
  end
end
